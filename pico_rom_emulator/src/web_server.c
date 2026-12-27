/*
 * web_server.c - WiFi + HTTP server for Pico W ROM emulator
 *
 * Runs on core 0. Connects to WiFi using credentials from SD card,
 * then serves a simple HTTP API for firmware upload and status.
 *
 * Uses lwIP raw TCP API in polling mode (pico_cyw43_arch_lwip_poll).
 */

#include "web_server.h"
#include "sd_storage.h"
#include "sd_image.h"
#include "snapshot.h"
#include "img_disk.h"
#include "ff.h"   /* f_unlink for DELETE /image/files/ */

/* Provided by main.c: the emulator runs on core1 and core0 only reports it. */
extern bool     rosco_sd_is_running(void);
extern uint32_t rosco_sd_image_blocks(void);
extern void     rosco_sd_get_wire_stats(uint32_t *transactions, uint32_t *rx,
                                        uint32_t *tx, uint32_t *commands,
                                        uint32_t *blocks, uint32_t *unknown,
                                        uint8_t *last_cmd);
extern void     rosco_sd_get_wire_stats2(uint32_t *bad_endbit,
                                         uint32_t *read_errors,
                                         uint32_t *byte_addressed);
extern void     rosco_sd_get_cmd_hist(uint16_t *dst, int n);
extern void     rosco_sd_get_frame_log(char *dst, int cap);
extern void     rosco_sd_get_txn_log(char *dst, int cap);
extern void     rosco_sd_get_lba_log(char *dst, int cap);
extern void     rosco_sd_get_tx_log(char *dst, int cap);
extern bool     rosco_sd_read_pins(bool *cs, bool *sck, bool *mosi, bool *miso,
                                   bool *contended);
extern bool     rosco_sd_probe_miso(bool *pu, bool *pd);
extern bool     rosco_sd_measure_rise(uint32_t *m, uint32_t *r);
extern void     rosco_sd_reset_pad_state(uint32_t *out);
extern bool     rosco_sd_reset_set_mode(bool assert_high, bool idle_drive);
extern void     rosco_sd_reset_get_mode(bool *assert_high, bool *idle_drive);
extern bool     rosco_sd_reset_level(void);
extern bool     rosco_sd_reset_wired(void);
extern void     rosco_sd_get_park_stats(uint32_t *retries, uint32_t *failed);
extern void     rosco_sd_get_pio_state(uint8_t *pc, uint8_t *txlvl,
                                       uint32_t *midbyte);
extern uint32_t rosco_wd_reboots(void);
extern uint32_t rosco_wd_last_core(void);
extern void     rosco_sd_get_bus_state(bool *cs_active, bool *host_absent,
                                       bool *miso_driven);
extern bool     rosco_sd_reset_host(uint32_t hold_ms);
#include "serial_bridge.h"
#include "rosco_reset.h"

#include <stdio.h>
#include <string.h>
#include <strings.h>  // strncasecmp
#include <stdlib.h>

#include "pico/stdlib.h"
#include "pico/multicore.h"
#include "pico/cyw43_arch.h"
#include "lwip/tcp.h"
#include "lwip/pbuf.h"

// memmem is a GNU extension, provide a local fallback
static void *local_memmem(const void *haystack, size_t hlen,
                           const void *needle, size_t nlen) {
    if (nlen == 0) return (void *)haystack;
    if (nlen > hlen) return NULL;
    const uint8_t *h = (const uint8_t *)haystack;
    const uint8_t *n = (const uint8_t *)needle;
    size_t limit = hlen - nlen + 1;
    for (size_t i = 0; i < limit; i++) {
        if (h[i] == n[0] && memcmp(h + i, n, nlen) == 0) {
            return (void *)(h + i);
        }
    }
    return NULL;
}
#define memmem local_memmem

// ---------------------------------------------------------------------------
// Configuration
// ---------------------------------------------------------------------------

#define HTTP_PORT           80
#define WIFI_CONNECT_TIMEOUT_MS  15000
#define MAX_HEADER_SIZE     2048    // Max HTTP header we buffer
#define UPLOAD_CHUNK_SIZE   4096    // Write to SD in 4KB chunks

// Firmware paths on SD card
#define FW_PATH_CURRENT     "/firmware/current.bin"
#define FW_PATH_BACKUP      "/firmware/backup.bin"

// File storage paths
#define BIN_DIR             "/bin/"
#define WIFI_CFG_PATH       "/wifi.cfg"

// ---------------------------------------------------------------------------
// Connection state machine for each TCP client
// ---------------------------------------------------------------------------

typedef enum {
    CONN_READING_HEADERS,   // Accumulating header bytes
    CONN_READING_BODY,      // Receiving request body (POST)
    CONN_UPLOAD_STREAM,     // Streaming multipart file data to SD
    CONN_DONE               // Response sent, waiting for close
} conn_phase_t;

typedef struct {
    conn_phase_t phase;

    // Header parsing
    char         headers[MAX_HEADER_SIZE];
    uint16_t     header_len;
    bool         headers_complete;

    // Parsed request line
    char         method[8];         // GET, POST
    char         path[64];          // /status, /upload/fw, etc.
    uint32_t     content_length;

    // Multipart upload state
    char         boundary[72];      // multipart boundary string
    bool         in_file_data;      // past the part headers
    uint32_t     file_bytes_written;
    bool         boundary_found;    // initial boundary located
    char         upload_path[96];   // target path on SD (/firmware/... or /bin/...)
    bool         upload_is_file;    // true: /upload/file (extract filename from part headers)
    bool         upload_to_image;   // true: /image/upload — target is the disk image (drive 1)
    bool         holds_card_lease;  // this connection borrowed the card from core1
    bool         upload_filename_resolved; // filename/target path resolved
    char         image_dir[16];     // ?dir= folder in the image ("" = root)

    // Body accumulation (for small JSON bodies like /reset)
    char         body_buf[256];
    uint16_t     body_len;
    uint32_t     body_remaining;

    // Outgoing body still to be written. lwIP here has MEM_SIZE = 4000, and
    // TCP_WRITE_FLAG_COPY allocates from that heap, so a body of a few KB
    // cannot go out in one tcp_write. What is left is pushed from
    // http_sent_cb() as the peer acknowledges and buffer space frees up.
    const char  *send_ptr;
    uint32_t     send_remaining;
} http_conn_t;

// ---------------------------------------------------------------------------
// Module state
// ---------------------------------------------------------------------------

static struct tcp_pcb *http_listen_pcb = NULL;
static bool           wifi_connected = false;
/* True only once cyw43_arch_init() has succeeded. web_server_poll() must not
 * touch the stack before that — see the note there. */
static bool           web_server_started = false;
static absolute_time_t boot_time;

// ---------------------------------------------------------------------------
// Forward declarations
// ---------------------------------------------------------------------------

static err_t  http_accept_cb(void *arg, struct tcp_pcb *newpcb, err_t err);
static err_t  http_recv_cb(void *arg, struct tcp_pcb *tpcb, struct pbuf *p, err_t err);
static err_t  http_sent_cb(void *arg, struct tcp_pcb *tpcb, u16_t len);
static void   http_err_cb(void *arg, err_t err);
static void   conn_close(struct tcp_pcb *tpcb, http_conn_t *conn);
static void   send_pending(struct tcp_pcb *tpcb, http_conn_t *conn);

static void   parse_request_line(http_conn_t *conn);
static void   parse_content_length(http_conn_t *conn);
static void   parse_multipart_boundary(http_conn_t *conn);

static void   handle_request(struct tcp_pcb *tpcb, http_conn_t *conn);
static void   handle_get_snapshots(struct tcp_pcb *tpcb, http_conn_t *conn);
static void   handle_post_snapshot(struct tcp_pcb *tpcb, http_conn_t *conn);
static void   handle_delete_snapshot(struct tcp_pcb *tpcb, http_conn_t *conn);
static void   handle_get_root(struct tcp_pcb *tpcb, http_conn_t *conn);
static void   handle_get_status(struct tcp_pcb *tpcb, http_conn_t *conn);
static void   handle_get_image_files(struct tcp_pcb *tpcb, http_conn_t *conn);
static void   handle_delete_image_file(struct tcp_pcb *tpcb, http_conn_t *conn);
static void   handle_post_upload(struct tcp_pcb *tpcb, http_conn_t *conn,
                                  const uint8_t *body, uint32_t body_len);
static void   handle_post_reset(struct tcp_pcb *tpcb, http_conn_t *conn);
static void   handle_not_found(struct tcp_pcb *tpcb, http_conn_t *conn);

// T027 - Serial endpoints (polling-based; not a true SSE stream due to
// lwIP raw callback limitations)
static void   handle_get_serial(struct tcp_pcb *tpcb, http_conn_t *conn);
static void   handle_post_serial(struct tcp_pcb *tpcb, http_conn_t *conn);

// T030 - File management endpoints
static void   handle_get_files(struct tcp_pcb *tpcb, http_conn_t *conn);
static void   handle_delete_file(struct tcp_pcb *tpcb, http_conn_t *conn);

// T034 - Config endpoints
static void   handle_get_config(struct tcp_pcb *tpcb, http_conn_t *conn);
static void   handle_post_config(struct tcp_pcb *tpcb, http_conn_t *conn);

// JSON helpers
static void   json_escape_into(char *dst, uint32_t dst_cap, const char *src);
static int    image_dir_param(http_conn_t *conn);
static void   json_escape_bytes_into(char *dst, uint32_t dst_cap,
                                      const uint8_t *src, uint32_t src_len);
static bool   json_extract_string(const char *json, const char *key,
                                   char *out, uint32_t out_cap);

static void   send_response(struct tcp_pcb *tpcb, http_conn_t *conn,
                             const char *status, const char *content_type,
                             const char *body, uint32_t body_len);
static void   send_json(struct tcp_pcb *tpcb, http_conn_t *conn,
                         const char *status, const char *json);

// Upload streaming helpers
static void   upload_init(http_conn_t *conn);
static void   upload_process_data(struct tcp_pcb *tpcb, http_conn_t *conn,
                                   const uint8_t *data, uint32_t len);
static void   upload_finish(struct tcp_pcb *tpcb, http_conn_t *conn);

// ---------------------------------------------------------------------------
// WiFi initialization
// ---------------------------------------------------------------------------

/*
 * WiFi reconnection.
 *
 * cyw43 does not re-associate by itself. web_server_poll() used to be one call
 * to cyw43_arch_poll(), so once the access point dropped us the link was gone
 * until someone power-cycled the board — and from the outside that is
 * indistinguishable from a crashed emulator, which is how it was misread twice.
 * The card kept being served correctly the whole time; only the web UI was
 * missing.
 *
 * Connect ASYNCHRONOUSLY. cyw43_arch_wifi_connect_timeout_ms() blocks for its
 * whole timeout, and core0 blocking is exactly what the watchdog now reboots
 * for, so a blocking reconnect would turn a recoverable dropout into a reset
 * loop. The async call returns immediately and the link status is polled.
 */
#define WIFI_LINK_CHECK_MS   2000
#define WIFI_BACKOFF_MIN_MS  5000
#define WIFI_BACKOFF_MAX_MS  30000
/* JOIN or NOIP for this long means association stalled — DHCP not answering,
 * say — so stop waiting and start over. */
#define WIFI_JOIN_PATIENCE_MS 20000

static char     wifi_ssid_saved[64];
static char     wifi_pass_saved[64];
static absolute_time_t wifi_next_check;
static absolute_time_t wifi_retry_after;
static absolute_time_t wifi_joining_since;
static uint32_t wifi_backoff_ms = WIFI_BACKOFF_MIN_MS;
static uint32_t wifi_reconnects;
static int      wifi_last_status = CYW43_LINK_UP;

uint32_t web_server_wifi_reconnects(void) { return wifi_reconnects; }

bool web_server_init(const char *ssid, const char *password,
                     const char *hostname) {
    boot_time = get_absolute_time();

    /* The credentials were read by core1, which owns the SD card. Reading them
     * here would mean two cores in FatFs at once (FF_FS_REENTRANT = 0). */
    printf("[WIFI] SSID: %s, hostname: %s\n", ssid, hostname);

    if (ssid[0] == '\0' || strcmp(ssid, "CHANGEME") == 0) {
        printf("[WIFI] No usable SSID. Create /wifi.cfg on the Pico's SD "
               "card:\n");
        printf("[WIFI]     ssid=YourNetwork\n");
        printf("[WIFI]     password=YourPassword\n");
        printf("[WIFI]     hostname=pico-rosco\n");
        printf("[WIFI] The SD emulator runs regardless; only the web UI "
               "needs this.\n");
        return false;
    }

    // Initialize CYW43 architecture (polling mode)
    if (cyw43_arch_init()) {
        printf("[WIFI] cyw43_arch_init failed\n");
        return false;
    }

    /* Kept for reconnection; core1 owns the card and cannot be asked again. */
    snprintf(wifi_ssid_saved, sizeof(wifi_ssid_saved), "%s", ssid);
    snprintf(wifi_pass_saved, sizeof(wifi_pass_saved), "%s", password);

    web_server_started = true;   /* the stack exists now; polling is legal */
    cyw43_arch_enable_sta_mode();

    // Set hostname for mDNS
    // Note: lwIP netif hostname is set before DHCP to advertise it
    extern struct netif *netif_default;
    if (netif_default) {
        netif_set_hostname(netif_default, hostname);
    }

    printf("[WIFI] Connecting to '%s'...\n", ssid);

    int err = cyw43_arch_wifi_connect_timeout_ms(ssid, password,
                                                  CYW43_AUTH_WPA2_AES_PSK,
                                                  WIFI_CONNECT_TIMEOUT_MS);
    if (err != 0) {
        printf("[WIFI] Connection failed (err=%d)\n", err);
        return false;
    }

    wifi_connected = true;

    // Print IP address
    if (netif_default) {
        printf("[WIFI] Connected! IP: %s\n",
               ipaddr_ntoa(netif_ip4_addr(netif_default)));
    }

    // Start HTTP server
    http_listen_pcb = tcp_new();
    if (!http_listen_pcb) {
        printf("[HTTP] Failed to create PCB\n");
        return false;
    }

    err_t bind_err = tcp_bind(http_listen_pcb, IP_ADDR_ANY, HTTP_PORT);
    if (bind_err != ERR_OK) {
        printf("[HTTP] Bind failed (err=%d)\n", bind_err);
        tcp_close(http_listen_pcb);
        http_listen_pcb = NULL;
        return false;
    }

    http_listen_pcb = tcp_listen(http_listen_pcb);
    if (!http_listen_pcb) {
        printf("[HTTP] Listen failed\n");
        return false;
    }

    tcp_accept(http_listen_pcb, http_accept_cb);

    printf("[HTTP] Server listening on port %d\n", HTTP_PORT);
    web_server_started = true;
    return true;
}

// ---------------------------------------------------------------------------
// Poll (called from core 0 main loop)
// ---------------------------------------------------------------------------

void web_server_poll(void) {
    /*
     * Polling an uninitialised cyw43 stack faults. web_server_init() is skipped
     * whenever core1 fails before publishing its config, and core0 then called
     * straight into here — so one SD failure on core1 killed core0 too, took
     * USB down with it, and made a physical replug the only way back.
     */
    if (!web_server_started) {
        return;
    }
    cyw43_arch_poll();

    if (!time_reached(wifi_next_check)) {
        return;
    }
    wifi_next_check = make_timeout_time_ms(WIFI_LINK_CHECK_MS);

    int st = cyw43_tcpip_link_status(&cyw43_state, CYW43_ITF_STA);
    if (st != wifi_last_status) {
        printf("[WIFI] link status %d -> %d\n", wifi_last_status, st);
        wifi_last_status = st;
    }

    if (st == CYW43_LINK_UP) {
        if (!wifi_connected && netif_default) {
            printf("[WIFI] back up, IP: %s\n",
                   ipaddr_ntoa(netif_ip4_addr(netif_default)));
        }
        wifi_connected   = true;
        wifi_backoff_ms  = WIFI_BACKOFF_MIN_MS;
        wifi_joining_since = nil_time;
        return;
    }

    wifi_connected = false;

    /* Associating, or associated without an address yet. Give it a while, but
     * not forever — a stalled join never resolves on its own. */
    if (st == CYW43_LINK_JOIN || st == CYW43_LINK_NOIP) {
        if (is_nil_time(wifi_joining_since)) {
            wifi_joining_since = get_absolute_time();
            return;
        }
        if (absolute_time_diff_us(wifi_joining_since, get_absolute_time())
                < (int64_t)WIFI_JOIN_PATIENCE_MS * 1000) {
            return;
        }
        printf("[WIFI] join stalled at status %d; starting over\n", st);
    }

    if (!time_reached(wifi_retry_after)) {
        return;
    }

    wifi_reconnects++;
    wifi_joining_since = nil_time;
    printf("[WIFI] reconnecting to '%s' (attempt %lu, next retry in %lums)\n",
           wifi_ssid_saved, (unsigned long)wifi_reconnects,
           (unsigned long)wifi_backoff_ms);

    int err = cyw43_arch_wifi_connect_async(wifi_ssid_saved, wifi_pass_saved,
                                            CYW43_AUTH_WPA2_AES_PSK);
    if (err != 0) {
        printf("[WIFI] connect_async failed (err=%d)\n", err);
    }

    wifi_retry_after = make_timeout_time_ms(wifi_backoff_ms);
    wifi_backoff_ms *= 2;
    if (wifi_backoff_ms > WIFI_BACKOFF_MAX_MS) {
        wifi_backoff_ms = WIFI_BACKOFF_MAX_MS;
    }
}

bool web_server_wifi_connected(void) {
    return wifi_connected;
}

int web_server_get_rssi(void) {
    int32_t rssi = 0;
    cyw43_wifi_get_rssi(&cyw43_state, &rssi);
    return (int)rssi;
}

// ---------------------------------------------------------------------------
// TCP callbacks
// ---------------------------------------------------------------------------

static err_t http_accept_cb(void *arg, struct tcp_pcb *newpcb, err_t err) {
    (void)arg;
    if (err != ERR_OK || !newpcb) return ERR_VAL;

    // Allocate per-connection state
    http_conn_t *conn = calloc(1, sizeof(http_conn_t));
    if (!conn) {
        tcp_abort(newpcb);
        return ERR_MEM;
    }
    conn->phase = CONN_READING_HEADERS;

    tcp_arg(newpcb, conn);
    tcp_recv(newpcb, http_recv_cb);
    tcp_sent(newpcb, http_sent_cb);
    tcp_err(newpcb, http_err_cb);

    // Lower priority so WiFi maintenance isn't starved
    tcp_setprio(newpcb, TCP_PRIO_MIN);

    return ERR_OK;
}

static err_t http_recv_cb(void *arg, struct tcp_pcb *tpcb, struct pbuf *p, err_t err) {
    http_conn_t *conn = (http_conn_t *)arg;

    // Connection closed by remote
    if (!p) {
        conn_close(tpcb, conn);
        return ERR_OK;
    }

    if (err != ERR_OK) {
        pbuf_free(p);
        conn_close(tpcb, conn);
        return err;
    }

    // Process all pbufs in the chain
    struct pbuf *q = p;
    while (q) {
        const uint8_t *data = (const uint8_t *)q->payload;
        uint16_t data_len = q->len;

        switch (conn->phase) {

        case CONN_READING_HEADERS: {
            // Append to header buffer
            uint16_t space = MAX_HEADER_SIZE - conn->header_len - 1;
            uint16_t copy = (data_len < space) ? data_len : space;
            memcpy(conn->headers + conn->header_len, data, copy);
            conn->header_len += copy;
            conn->headers[conn->header_len] = '\0';

            // Check for end of headers (\r\n\r\n)
            char *hdr_end = strstr(conn->headers, "\r\n\r\n");
            if (hdr_end) {
                conn->headers_complete = true;
                uint32_t header_total = (uint32_t)(hdr_end - conn->headers) + 4;

                parse_request_line(conn);
                parse_content_length(conn);

                // Any data after the header boundary is body data
                uint32_t body_in_this_chunk = conn->header_len - header_total;
                const uint8_t *body_start = (const uint8_t *)(conn->headers + header_total);

                if (strcmp(conn->method, "GET") == 0 || conn->content_length == 0) {
                    // No body expected
                    handle_request(tpcb, conn);
                } else if (strcmp(conn->path, "/upload/fw") == 0 ||
                           strcmp(conn->path, "/upload/file") == 0 ||
                           strcmp(conn->path, "/image/upload") == 0) {
                    // Multipart upload -- stream to SD
                    conn->upload_to_image =
                        (strcmp(conn->path, "/image/upload") == 0);
                    conn->upload_is_file =
                        conn->upload_to_image ||
                        (strcmp(conn->path, "/upload/file") == 0);
                    parse_multipart_boundary(conn);
                    upload_init(conn);
                    conn->phase = CONN_UPLOAD_STREAM;
                    conn->body_remaining = conn->content_length - body_in_this_chunk;
                    if (body_in_this_chunk > 0) {
                        upload_process_data(tpcb, conn, body_start, body_in_this_chunk);
                    }
                    if (conn->body_remaining == 0) {
                        upload_finish(tpcb, conn);
                    }
                } else {
                    // Small body (e.g., JSON for /reset)
                    conn->phase = CONN_READING_BODY;
                    conn->body_remaining = conn->content_length;
                    if (body_in_this_chunk > 0) {
                        uint16_t bc = (body_in_this_chunk < sizeof(conn->body_buf))
                                      ? body_in_this_chunk : sizeof(conn->body_buf) - 1;
                        memcpy(conn->body_buf, body_start, bc);
                        conn->body_len = bc;
                        conn->body_remaining -= body_in_this_chunk;
                    }
                    if (conn->body_remaining == 0) {
                        conn->body_buf[conn->body_len] = '\0';
                        handle_request(tpcb, conn);
                    }
                }
            }
            break;
        }

        case CONN_READING_BODY: {
            uint16_t space = sizeof(conn->body_buf) - conn->body_len - 1;
            uint16_t copy = (data_len < space) ? data_len : space;
            memcpy(conn->body_buf + conn->body_len, data, copy);
            conn->body_len += copy;
            conn->body_remaining -= data_len; // track full length even if we don't buffer all

            if (conn->body_remaining == 0) {
                conn->body_buf[conn->body_len] = '\0';
                handle_request(tpcb, conn);
            }
            break;
        }

        case CONN_UPLOAD_STREAM: {
            upload_process_data(tpcb, conn, data, data_len);
            if (data_len >= conn->body_remaining) {
                conn->body_remaining = 0;
            } else {
                conn->body_remaining -= data_len;
            }
            if (conn->body_remaining == 0) {
                upload_finish(tpcb, conn);
            }
            break;
        }

        case CONN_DONE:
            // Ignore further data after response sent
            break;
        }

        q = q->next;
    }

    tcp_recved(tpcb, p->tot_len);
    pbuf_free(p);
    return ERR_OK;
}

static err_t http_sent_cb(void *arg, struct tcp_pcb *tpcb, u16_t len) {
    (void)len;
    http_conn_t *conn = (http_conn_t *)arg;
    if (!conn) {
        return ERR_OK;
    }

    /* Buffer space has just freed up; push whatever is left of the body.
     * Closing before it is all out is what produced blank pages. */
    if (conn->send_remaining > 0) {
        send_pending(tpcb, conn);
        return ERR_OK;
    }

    if (conn->phase == CONN_DONE) {
        conn_close(tpcb, conn);
    }
    return ERR_OK;
}

static void http_err_cb(void *arg, err_t err) {
    (void)err;
    http_conn_t *conn = (http_conn_t *)arg;
    if (conn) {
        free(conn);
    }
}

static void conn_close(struct tcp_pcb *tpcb, http_conn_t *conn) {
    if (conn) {
        free(conn);
    }
    if (tpcb) {
        tcp_arg(tpcb, NULL);
        tcp_recv(tpcb, NULL);
        tcp_sent(tpcb, NULL);
        tcp_err(tpcb, NULL);
        tcp_close(tpcb);
    }
}

// ---------------------------------------------------------------------------
// Header parsing helpers
// ---------------------------------------------------------------------------

static void parse_request_line(http_conn_t *conn) {
    // Parse "GET /path HTTP/1.1\r\n"
    const char *p = conn->headers;

    // Method
    int i = 0;
    while (*p && *p != ' ' && i < (int)sizeof(conn->method) - 1) {
        conn->method[i++] = *p++;
    }
    conn->method[i] = '\0';

    // Skip space
    while (*p == ' ') p++;

    // Path
    i = 0;
    while (*p && *p != ' ' && *p != '?' && i < (int)sizeof(conn->path) - 1) {
        conn->path[i++] = *p++;
    }
    conn->path[i] = '\0';
}

static void parse_content_length(http_conn_t *conn) {
    conn->content_length = 0;
    // Case-insensitive search for Content-Length header
    const char *cl = conn->headers;
    while ((cl = strchr(cl, '\n')) != NULL) {
        cl++;  // skip past \n
        if (strncasecmp(cl, "Content-Length:", 15) == 0) {
            const char *val = cl + 15;
            while (*val == ' ') val++;
            conn->content_length = (uint32_t)strtoul(val, NULL, 10);
            return;
        }
    }
}

static void parse_multipart_boundary(http_conn_t *conn) {
    conn->boundary[0] = '\0';
    const char *ct = conn->headers;
    while ((ct = strchr(ct, '\n')) != NULL) {
        ct++;
        if (strncasecmp(ct, "Content-Type:", 13) == 0) {
            const char *b = strstr(ct, "boundary=");
            if (b) {
                b += 9;
                // Boundary may or may not be quoted
                if (*b == '"') b++;
                int i = 0;
                while (*b && *b != '\r' && *b != '\n' && *b != '"' &&
                       i < (int)sizeof(conn->boundary) - 1) {
                    conn->boundary[i++] = *b++;
                }
                conn->boundary[i] = '\0';
            }
            return;
        }
    }
}

// ---------------------------------------------------------------------------
// Request routing
// ---------------------------------------------------------------------------

static void handle_request(struct tcp_pcb *tpcb, http_conn_t *conn) {
    printf("[HTTP] %s %s\n", conn->method, conn->path);

    if (strcmp(conn->method, "GET") == 0) {
        if (strcmp(conn->path, "/") == 0) {
            handle_get_root(tpcb, conn);
        } else if (strcmp(conn->path, "/reset/state") == 0) {
            uint32_t p[8] = {0};
            rosco_sd_reset_pad_state(p);
            bool m_ah = false, m_id = false;
            rosco_sd_reset_get_mode(&m_ah, &m_id);
            static char rj[360];
            snprintf(rj, sizeof(rj),
                     "{\"pin\":%d,\"output_enable\":%lu,\"output_value\":%lu,"
                     "\"pull_up\":%lu,\"pull_down\":%lu,\"input_enable\":%lu,"
                     "\"output_disable\":%lu,\"funcsel\":%lu,\"level\":%lu,"
                     "\"assert_high\":%d,\"idle_drive\":%d,"
                     "\"verdict\":\"%s\"}",
                     ROSCO_RESET_PIN,
                     (unsigned long)p[0], (unsigned long)p[1],
                     (unsigned long)p[2], (unsigned long)p[3],
                     (unsigned long)p[4], (unsigned long)p[5],
                     (unsigned long)p[6], (unsigned long)p[7],
                     m_ah, m_id,
                     p[0] ? (p[1] ? "DRIVING HIGH"
                                  : "DRIVING LOW - asserting reset")
                          : (p[3] ? "input, pull-down engaged"
                                  : (p[2] ? "input, pull-up engaged"
                                          : "released: input, no pulls")));
            send_json(tpcb, conn, "200 OK", rj);
        } else if (strcmp(conn->path, "/pins") == 0) {
            bool cs=0, sck=0, mosi=0, miso=0, cont=0;
            bool tested = rosco_sd_read_pins(&cs, &sck, &mosi, &miso, &cont);
            bool pu = 0, pd = 0;
            bool probed = rosco_sd_probe_miso(&pu, &pd);
            const char *verdict =
                !probed        ? "not probed (bus active)" :
                (!pu)          ? "FAULT: downstream pulls LOW against a 50k pull-up" :
                (pd)           ? "FAULT: something downstream DRIVES high" :
                                 "high-impedance downstream: a normal host input, "
                                 "OR an open circuit - this cannot tell them apart";
            uint32_t mt = 0, rt = 0;
            bool measured = rosco_sd_measure_rise(&mt, &rt);
            /* A wire plus a host input carries far more capacitance than a bare
             * pad, so it charges much more slowly through the same 50k. */
            const char *wire = !measured ? "not measured (bus active)"
                             : (rt < 50)               ? "measurement has no resolution; ignore"
                             : (mt > rt * 2)           ? "wire present: MISO charges much slower than an unconnected pin"
                             : (mt < (rt * 3) / 2)     ? "SUSPECT OPEN: MISO charges like an unconnected pin"
                             : "inconclusive";
            bool bs_cs = 0, bs_abs = 0, bs_drv = 0;
            rosco_sd_get_bus_state(&bs_cs, &bs_abs, &bs_drv);
            char j[768];
            snprintf(j, sizeof(j),
                     "{\"cs\":%d,\"sck\":%d,\"mosi\":%d,\"miso\":%d,"
                     "\"miso_contended\":%s,\"tested\":%s,"
                     "\"miso_pullup_reads\":%d,\"miso_pulldown_reads\":%d,"
                     "\"probed\":%s,\"miso_verdict\":\"%s\","
                     "\"miso_rise_ticks\":%lu,\"unconnected_ref_ticks\":%lu,"
                     "\"wire_verdict\":\"%s\","
                     "\"cs_active\":%d,\"host_absent\":%d,\"miso_driven\":%d,"
                     "\"reset_idle_high\":%d,\"reset_shifter\":%d}",
                     cs, sck, mosi, miso,
                     cont ? "true" : "false", tested ? "true" : "false",
                     pu, pd, probed ? "true" : "false", verdict,
                     (unsigned long)mt, (unsigned long)rt, wire,
                     bs_cs, bs_abs, bs_drv,
                     rosco_sd_reset_level(), rosco_sd_reset_wired());
            send_json(tpcb, conn, "200 OK", j);
        } else if (strcmp(conn->path, "/status") == 0) {
            handle_get_status(tpcb, conn);
        } else if (strcmp(conn->path, "/serial") == 0) {
            handle_get_serial(tpcb, conn);
        } else if (strcmp(conn->path, "/image/files") == 0) {
            handle_get_image_files(tpcb, conn);
        } else if (strcmp(conn->path, "/image/snapshots") == 0) {
            handle_get_snapshots(tpcb, conn);
        } else if (strcmp(conn->path, "/files") == 0) {
            handle_get_files(tpcb, conn);
        } else if (strcmp(conn->path, "/config") == 0) {
            handle_get_config(tpcb, conn);
        } else {
            handle_not_found(tpcb, conn);
        }
    } else if (strcmp(conn->method, "POST") == 0) {
        if (strcmp(conn->path, "/reset/mode") == 0) {
            /* Which polarity and idle state suit the switching hardware cannot
             * be known from here, and a wrong guess holds the host in permanent
             * reset. Settable, so finding out costs one request rather than one
             * reflash. Applied immediately. */
            bool ah = strstr(conn->body_buf, "\"assert_high\":true") != NULL;
            bool id = strstr(conn->body_buf, "\"idle_drive\":true")  != NULL;
            bool ok = rosco_sd_reset_set_mode(ah, id);
            static char mj[220];
            snprintf(mj, sizeof(mj),
                     ok ? "{\"ok\":true,\"assert_high\":%d,\"idle_drive\":%d}"
                        : "{\"ok\":false,\"error\":\"assert_high with a high-Z idle "
                          "leaves a transistor base floating, which holds reset\","
                          "\"assert_high\":%d,\"idle_drive\":%d}",
                     ah, id);
            send_json(tpcb, conn, ok ? "200 OK" : "400 Bad Request", mj);
        } else if (strcmp(conn->path, "/rosco/reset") == 0) {
            /* Zero the counters and reset the host, so what follows is exactly
             * one boot. This is why the endpoint does both. */
            uint32_t hold = 0;
            const char *h = strstr(conn->body_buf, "\"hold_ms\"");
            if (h) { h += 9; while (*h == ' ' || *h == ':') h++; hold = (uint32_t)atoi(h); }
            /* Reports what happened, not that the request parsed. Pulsing a
             * pin wired to nothing used to answer ok:true, and a reset that
             * silently did not happen reads as the host ignoring it. */
            bool pulsed = rosco_sd_reset_host(hold);
            send_json(tpcb, conn, pulsed ? "200 OK" : "503 Service Unavailable",
                      pulsed
                        ? "{\"ok\":true,\"action\":\"counters zeroed, rosco reset\"}"
                        : "{\"ok\":false,\"error\":\"no level shifter detected on the "
                          "reset pin; counters zeroed, rosco NOT reset\"}");
        } else if (strcmp(conn->path, "/reset") == 0) {
            handle_post_reset(tpcb, conn);
        } else if (strcmp(conn->path, "/serial") == 0) {
            handle_post_serial(tpcb, conn);
        } else if (strcmp(conn->path, "/config") == 0) {
            handle_post_config(tpcb, conn);
        } else if (strncmp(conn->path, "/image/snapshots/", 17) == 0) {
            handle_post_snapshot(tpcb, conn);
        } else if (strcmp(conn->path, "/upload/fw") == 0 ||
                   strcmp(conn->path, "/upload/file") == 0 ||
                   strcmp(conn->path, "/image/upload") == 0) {
            // Upload is handled via streaming, shouldn't reach here
            // unless content_length was 0
            send_json(tpcb, conn, "400 Bad Request",
                      "{\"ok\":false,\"error\":\"empty upload\"}");
        } else {
            handle_not_found(tpcb, conn);
        }
    } else if (strcmp(conn->method, "DELETE") == 0) {
        if (strncmp(conn->path, "/image/files/", 13) == 0) {
            handle_delete_image_file(tpcb, conn);
        } else if (strncmp(conn->path, "/image/snapshots/", 17) == 0) {
            handle_delete_snapshot(tpcb, conn);
        } else if (strncmp(conn->path, "/files/", 7) == 0) {
            handle_delete_file(tpcb, conn);
        } else {
            handle_not_found(tpcb, conn);
        }
    } else {
        handle_not_found(tpcb, conn);
    }
}

// ---------------------------------------------------------------------------
// GET / - Simple status page (placeholder for T019 real UI)
// ---------------------------------------------------------------------------

static const char INDEX_HTML[] =
    "<!DOCTYPE html><html><head>"
    "<title>rosco SD card emulator</title>"
    "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
    "<style>"
    "body{font-family:system-ui,sans-serif;max-width:860px;margin:2em auto;"
    "padding:0 1em;color:#222}"
    "h1{margin-bottom:.1em}h2{margin-top:1.6em;font-size:1.1em;color:#444}"
    ".sub{color:#777;margin-top:0}"
    ".grid{display:grid;grid-template-columns:repeat(auto-fit,minmax(150px,1fr));"
    "gap:.6em;margin:1em 0}"
    ".card{background:#f5f6f8;border-radius:6px;padding:.7em .9em}"
    ".card .k{font-size:.75em;color:#777;text-transform:uppercase;"
    "letter-spacing:.04em}"
    ".card .v{font-size:1.15em;font-weight:600;margin-top:.15em}"
    "table{border-collapse:collapse;width:100%;font-size:.92em}"
    "th,td{text-align:left;padding:.35em .5em;border-bottom:1px solid #e3e3e3}"
    "th{color:#666;font-weight:600;font-size:.8em;text-transform:uppercase}"
    "td.n{text-align:right;font-variant-numeric:tabular-nums}"
    "code{background:#eef;padding:.1em .3em;border-radius:3px;font-size:.9em}"
    ".dir{color:#06c;font-weight:600}"
    ".btn{padding:.5em 1em;margin:.3em .3em .3em 0;background:#0066cc;"
    "color:#fff;border:none;border-radius:4px;cursor:pointer;font-size:.95em}"
    ".del{background:#fff;border:1px solid #d33;color:#d33;border-radius:3px;"
    "padding:.15em .5em;cursor:pointer;font-size:.8em}"
    ".del:hover{background:#d33;color:#fff}"
    ".warn{background:#fff6e0;border-left:3px solid #e8a33d;padding:.6em .9em;"
    "border-radius:4px;margin:.8em 0}"
    "</style></head><body>"
    "<h1>rosco SD card emulator</h1>"
    "<p class=\"sub\">The Pico is pretending to be the SD card on rosco's "
    "SPI bus. This page shows what rosco will see.</p>"

    "<h2>Emulated card</h2>"
    "<div class=\"grid\" id=\"cards\"></div>"

    "<h2>Contents of the image</h2>"
    "<div id=\"imgmeta\" class=\"sub\"></div>"
    "<table><thead><tr><th>Name</th><th>8.3 name (what rosco sees)</th>"
    "<th class=\"n\">Size</th><th></th></tr></thead>"
    "<tbody id=\"files\"><tr><td colspan=\"4\">Loading...</td></tr></tbody>"
    "</table>"

    "<h2>Add a file to the image</h2>"
    "<form id=\"up\" onsubmit=\"return upload(event)\">"
    "<input type=\"file\" id=\"f\" name=\"file\">"
    "<button class=\"btn\" type=\"submit\">Upload into image</button>"
    "</form>"
    "<div id=\"upmsg\" class=\"sub\"></div>"

    "<h2>Controls</h2>"
    "<button class=\"btn\" onclick=\"reloadImage()\">Reload image from card</button>"
    "<p class=\"sub\">Takes effect once rosco's chip select has been idle. "
    "Note that rosco caches FAT structures, so it must be reset before it will "
    "see a changed filesystem.</p>"

    "<script>"
    "function fmt(n){if(n<1024)return n+' B';"
    "if(n<1048576)return (n/1024).toFixed(1)+' KB';"
    "return (n/1048576).toFixed(2)+' MB'}"
    "function card(k,v){return '<div class=\"card\"><div class=\"k\">'+k+"
    "'</div><div class=\"v\">'+v+'</div></div>'}"
    "function st(){fetch('/status').then(r=>r.json()).then(j=>{"
    "document.getElementById('cards').innerHTML="
    "card('Capacity',fmt(j.image_kb*1024))+"
    "card('Blocks',j.image_blocks)+"
    "card('Blocks served',j.blocks_served)+"
    "card('Blocks written',j.blocks_written)+"
    "card('Emulator',j.emulator_running?'running':'stopped')+"
    "card('SD card',j.sd_present?'mounted':'absent')+"
    "card('Uptime',j.uptime_s+' s');"
    "if(j.wd_reboots)card('Watchdog resets',j.wd_reboots+' (core '+j.wd_stalled_core+')');"
    "if(j.wifi_reconnects)card('WiFi reconnects',j.wifi_reconnects);"
    "card('rosco reset line',j.reset_idle_high?'released (idle high)':'HELD LOW');"
    "}).catch(()=>{})}"
    "function files(){fetch('/image/files').then(r=>r.json()).then(j=>{"
    "var m=document.getElementById('imgmeta');"
    "var b=document.getElementById('files');"
    "if(!j.ok){m.innerHTML='<div class=\"warn\">Could not read the image: '+"
    "(j.error||'unknown')+'</div>';b.innerHTML='';return}"
    "m.textContent=j.image+'  -  FAT'+j.fat_bits+', '+j.clusters+"
    "' clusters, filesystem at sector '+j.lba_begin+"
    "(j.truncated?'  (listing capped)':'');"
    "if(!j.files.length){b.innerHTML='<tr><td colspan=4>Image is empty</td></tr>';"
    "return}"
    "var t=0,h='';j.files.forEach(f=>{t+=f.size;"
    "h+='<tr><td'+(f.dir?' class=\"dir\"':'')+'>'+f.name+(f.dir?'/':'')+"
    "'</td><td><code>'+f['short']+'</code></td><td class=\"n\">'+"
    "(f.dir?'':fmt(f.size))+'</td><td>'+(f.dir?'':"
    "'<button class=\"del\" onclick=\"delf(\\''+f.name+'\\')\">delete</button>')"
    "+'</td></tr>'});"
    "h+='<tr><td colspan=2><b>'+j.count+' entries</b></td>'+"
    "'<td class=\"n\"><b>'+fmt(t)+'</b></td><td></td></tr>';"
    "b.innerHTML=h;"
    "}).catch(()=>{document.getElementById('files').innerHTML="
    "'<tr><td colspan=4>Unable to load listing</td></tr>'})}"
    "function delf(n){if(!confirm('Delete '+n+' from the image?'))return;"
    "fetch('/image/files/'+encodeURIComponent(n),{method:'DELETE'})"
    ".then(r=>r.json()).then(j=>{var m=document.getElementById('upmsg');"
    "if(j.ok){m.innerHTML='<div class=\"warn\">Deleted '+n+'. Reset rosco "
    "before it will notice.</div>'}else{m.textContent='Delete failed: '+"
    "(j.error||'unknown')}"
    "setTimeout(function(){files();st()},600)})"
    ".catch(()=>{document.getElementById('upmsg').textContent="
    "'Delete request failed.'})}"
    "function upload(e){e.preventDefault();"
    "var fi=document.getElementById('f');var m=document.getElementById('upmsg');"
    "if(!fi.files.length){m.textContent='Choose a file first.';return false}"
    "var fd=new FormData();fd.append('file',fi.files[0]);"
    "m.textContent='Uploading '+fi.files[0].name+'...';"
    "fetch('/image/upload',{method:'POST',body:fd}).then(r=>r.json())"
    ".then(j=>{m.innerHTML='<div class=\"warn\">Written into the image. "
    "Reset rosco before it will see it.</div>';files();st()})"
    ".catch(()=>{m.textContent='Upload failed.'});return false}"
    "function reloadImage(){fetch('/reset',{method:'POST',"
    "headers:{'Content-Type':'application/json'},body:'{}'})"
    ".then(r=>r.json()).then(j=>{setTimeout(function(){st();files()},1200)})}"
    "st();files();setInterval(st,2000);"
    "</script></body></html>";

static void handle_get_root(struct tcp_pcb *tpcb, http_conn_t *conn) {
    send_response(tpcb, conn, "200 OK", "text/html",
                  INDEX_HTML, sizeof(INDEX_HTML) - 1);
}

// ---------------------------------------------------------------------------
// GET /image/files - what is inside the served disk image
//
// Served entirely from the cache core1 built. Parsing the image means reading
// it through FatFs, and only core1 may touch the card (FF_FS_REENTRANT = 0),
// so this handler must never call fatdir_* itself.
// ---------------------------------------------------------------------------

/* GET /image/files?dir=NAME - one folder of the image. The cached listing
 * covers only the root, so this reads the folder through FatFs, with the
 * card borrowed from core1 as for uploads. */
static void handle_get_image_dir(struct tcp_pcb *tpcb, http_conn_t *conn) {
    static char json[6144];
    char esc[96];
    int len, n = 0;

    if (!sd_image_lease_acquire(5000)) {
        send_json(tpcb, conn, "503 Service Unavailable",
                  "{\"ok\":false,\"error\":\"card busy; is rosco mid-read?\"}");
        return;
    }
    char path[32];
    snprintf(path, sizeof(path), "%s/%s", IMG_DISK_PATH, conn->image_dir);
    DIR dir;
    FILINFO fi;
    FRESULT fr = f_opendir(&dir, path);
    json_escape_into(esc, sizeof(esc), conn->image_dir);
    len = snprintf(json, sizeof(json), "{\"image\":\"%s\",\"dir\":\"%s\",",
                   SD_IMAGE_PATH, esc);
    if (fr != FR_OK) {
        sd_image_lease_release();
        snprintf(json + len, sizeof(json) - len,
                 "\"ok\":false,\"error\":\"%s\",\"fr\":%d}",
                 fr == FR_NO_PATH ? "no such folder in the image"
                                  : "f_opendir failed", (int)fr);
        send_json(tpcb, conn, fr == FR_NO_PATH ? "404 Not Found"
                                               : "500 Internal Server Error",
                  json);
        return;
    }
    len += snprintf(json + len, sizeof(json) - len, "\"ok\":true,\"files\":[");
    bool truncated = false;
    while (f_readdir(&dir, &fi) == FR_OK && fi.fname[0]) {
        if (len > (int)sizeof(json) - 160) {
            truncated = true;
            break;
        }
        json_escape_into(esc, sizeof(esc), fi.fname);
        len += snprintf(json + len, sizeof(json) - len,
                        "%s{\"name\":\"%s\",\"size\":%lu,\"dir\":%s}",
                        n++ ? "," : "", esc, (unsigned long)fi.fsize,
                        (fi.fattrib & AM_DIR) ? "true" : "false");
    }
    f_closedir(&dir);
    sd_image_lease_release();
    snprintf(json + len, sizeof(json) - len,
             "],\"count\":%d,\"truncated\":%s}", n,
             truncated ? "true" : "false");
    send_json(tpcb, conn, "200 OK", json);
}

static void handle_get_image_files(struct tcp_pcb *tpcb, http_conn_t *conn) {
    int d = image_dir_param(conn);
    if (d < 0) {
        send_json(tpcb, conn, "400 Bad Request",
                  "{\"ok\":false,\"error\":\"invalid dir\"}");
        return;
    }
    if (d > 0) {
        handle_get_image_dir(tpcb, conn);
        return;
    }
    /* Core1 may be rebuilding the listing right now — the UI asks for it the
     * instant an upload returns. Wait for the rebuild rather than serving a
     * half-built directory. */
    sd_image_listing_wait(2000);

    const fatdir_entry_t *entries = NULL;
    bool truncated = false;
    int n = sd_image_get_listing(&entries, &truncated);
    int status = sd_image_listing_status();
    const fatdir_info_t *info = sd_image_get_info();

    /* Built in one buffer and sent in a single response: the listing is
     * bounded at SD_IMAGE_MAX_ENTRIES and names are short. */
    static char json[8192];
    int len = 0;

    len += snprintf(json + len, sizeof(json) - len,
                    "{\"image\":\"%s\",\"ok\":%s,",
                    SD_IMAGE_PATH, status == 0 ? "true" : "false");

    if (status != 0) {
        len += snprintf(json + len, sizeof(json) - len,
                        "\"error\":\"%s\",", fatdir_strerror(status));
    } else {
        len += snprintf(json + len, sizeof(json) - len,
                        "\"fat_bits\":%d,\"clusters\":%lu,"
                        "\"lba_begin\":%lu,",
                        info->fat_bits,
                        (unsigned long)info->clusters,
                        (unsigned long)info->lba_begin);
    }

    len += snprintf(json + len, sizeof(json) - len,
                    "\"truncated\":%s,\"count\":%d,\"files\":[",
                    truncated ? "true" : "false", n);

    for (int i = 0; i < n; i++) {
        /* Leave room for the closing "]}" plus a NUL. */
        if (len > (int)sizeof(json) - 160) {
            truncated = true;
            break;
        }
        len += snprintf(json + len, sizeof(json) - len,
                        "%s{\"name\":\"%s\",\"short\":\"%s\","
                        "\"size\":%lu,\"dir\":%s,\"attr\":%u}",
                        i ? "," : "",
                        entries[i].name, entries[i].shortname,
                        (unsigned long)entries[i].size,
                        entries[i].is_dir ? "true" : "false",
                        (unsigned)entries[i].attr);
    }

    snprintf(json + len, sizeof(json) - len, "]}");

    send_json(tpcb, conn, "200 OK", json);
}

// ---------------------------------------------------------------------------
// Image snapshots (snapshot.c)
//
//   GET    /image/snapshots                 job progress, last result, list
//   POST   /image/snapshots/<name>          save the served image as <name>
//   POST   /image/snapshots/<name>/restore  put <name> back as the image
//   DELETE /image/snapshots/<name>          remove a snapshot
//
// Save and restore start a background job and answer at once; poll the GET.
// ---------------------------------------------------------------------------

static void handle_get_snapshots(struct tcp_pcb *tpcb, http_conn_t *conn) {
    static char json[2048];
    snapshot_status_json(json, sizeof(json));
    send_json(tpcb, conn, "200 OK", json);
}

static void snapshot_reply(struct tcp_pcb *tpcb, http_conn_t *conn, bool ok,
                           const char *what, const char *name,
                           const char *err) {
    char json[192];
    if (ok) {
        snprintf(json, sizeof(json), "{\"ok\":true,\"%s\":\"%s\"}",
                 what, name);
        send_json(tpcb, conn, "200 OK", json);
    } else {
        char esc[128];
        json_escape_into(esc, sizeof(esc), err);
        snprintf(json, sizeof(json), "{\"ok\":false,\"error\":\"%s\"}", esc);
        send_json(tpcb, conn, "409 Conflict", json);
    }
}

static void handle_post_snapshot(struct tcp_pcb *tpcb, http_conn_t *conn) {
    char name[SNAPSHOT_NAME_MAX + 16];
    snprintf(name, sizeof(name), "%s", conn->path + 17);
    bool restore = false;
    char *slash = strchr(name, '/');
    if (slash) {
        if (strcmp(slash, "/restore") != 0) {
            handle_not_found(tpcb, conn);
            return;
        }
        *slash = '\0';
        restore = true;
    }
    if (!snapshot_name_valid(name)) {
        send_json(tpcb, conn, "400 Bad Request",
                  "{\"ok\":false,\"error\":\"invalid name (letters, digits, "
                  "- and _, up to 24)\"}");
        return;
    }
    char err[96] = "";
    bool ok = restore ? snapshot_start_restore(name, err, sizeof(err))
                      : snapshot_start_save(name, err, sizeof(err));
    snapshot_reply(tpcb, conn, ok, restore ? "restoring" : "saving", name, err);
}

static void handle_delete_snapshot(struct tcp_pcb *tpcb, http_conn_t *conn) {
    const char *name = conn->path + 17;
    if (!snapshot_name_valid(name)) {
        send_json(tpcb, conn, "400 Bad Request",
                  "{\"ok\":false,\"error\":\"invalid name\"}");
        return;
    }
    char err[96] = "";
    bool ok = snapshot_delete(name, err, sizeof(err));
    snapshot_reply(tpcb, conn, ok, "deleted", name, err);
}

// ---------------------------------------------------------------------------
// DELETE /image/files/<name> - remove a file from inside the disk image
//
// Same discipline as the upload path: borrow the card from core1, act, hand it
// straight back, then ask core1 to re-read the directory. Refreshing here
// would parse on the wrong core and, while the lease is held, read nothing.
// ---------------------------------------------------------------------------

static void handle_delete_image_file(struct tcp_pcb *tpcb, http_conn_t *conn) {
    const char *name = conn->path + 13;   /* past "/image/files/" */

    /* Reject anything that could escape the image's root. The name comes
     * straight off the wire; a path separator or a parent reference here would
     * be an unlink somewhere we did not intend. */
    if (name[0] == '\0' || strchr(name, '/') || strchr(name, '\\') ||
        strstr(name, "..")) {
        send_json(tpcb, conn, "400 Bad Request",
                  "{\"ok\":false,\"error\":\"invalid filename\"}");
        return;
    }
    if (image_dir_param(conn) < 0) {
        send_json(tpcb, conn, "400 Bad Request",
                  "{\"ok\":false,\"error\":\"invalid dir\"}");
        return;
    }

    if (!sd_image_lease_acquire(5000)) {
        send_json(tpcb, conn, "503 Service Unavailable",
                  "{\"ok\":false,\"error\":\"card busy; is rosco mid-read?\"}");
        return;
    }

    char path[128];
    if (conn->image_dir[0])
        snprintf(path, sizeof(path), "%s/%s/%s", IMG_DISK_PATH,
                 conn->image_dir, name);
    else
        snprintf(path, sizeof(path), "%s/%s", IMG_DISK_PATH, name);
    FRESULT fr = f_unlink(path);

    sd_image_lease_release();
    sd_image_request_listing_refresh();

    printf("[HTTP] delete %s -> %d\n", path, (int)fr);

    if (fr == FR_OK) {
        char json[192];
        char esc[96];
        json_escape_into(esc, sizeof(esc), name);
        snprintf(json, sizeof(json),
                 "{\"ok\":true,\"deleted\":\"%s\"}", esc);
        send_json(tpcb, conn, "200 OK", json);
    } else if (fr == FR_NO_FILE || fr == FR_NO_PATH) {
        send_json(tpcb, conn, "404 Not Found",
                  "{\"ok\":false,\"error\":\"no such file in the image\"}");
    } else {
        char json[160];
        snprintf(json, sizeof(json),
                 "{\"ok\":false,\"error\":\"f_unlink failed\",\"fr\":%d}",
                 (int)fr);
        send_json(tpcb, conn, "500 Internal Server Error", json);
    }
}

// ---------------------------------------------------------------------------
// GET /status - JSON status
// ---------------------------------------------------------------------------

static void handle_get_status(struct tcp_pcb *tpcb, http_conn_t *conn) {
    uint32_t uptime_s = (uint32_t)(absolute_time_diff_us(boot_time, get_absolute_time())
                                   / 1000000ULL);
    int rssi = web_server_get_rssi();
    uint32_t blocks = rosco_sd_image_blocks();
    uint8_t  pio_pc = 0, pio_txlvl = 0;
    uint32_t pio_midbyte = 0;
    rosco_sd_get_pio_state(&pio_pc, &pio_txlvl, &pio_midbyte);
    uint32_t park_retries = 0, park_failed = 0;
    rosco_sd_get_park_stats(&park_retries, &park_failed);

    uint32_t w_cs, w_rx, w_tx, w_cmds, w_blocks, w_unknown;
    uint8_t  w_last;
    rosco_sd_get_wire_stats(&w_cs, &w_rx, &w_tx, &w_cmds, &w_blocks,
                            &w_unknown, &w_last);
    uint32_t w_badend, w_rderr;
    uint32_t w_byteaddr;
    rosco_sd_get_wire_stats2(&w_badend, &w_rderr, &w_byteaddr);

    /* Command histogram as "CMD0:20 CMD8:1 ..." — compact enough to sit in the
     * status JSON, and the only way to see which indices actually arrive. */
    uint16_t hv[64];
    rosco_sd_get_cmd_hist(hv, 64);
    static char hist[320];
    int hp = 0;
    for (int i = 0; i < 64 && hp < (int)sizeof(hist) - 16; i++) {
        if (hv[i]) {
            hp += snprintf(hist + hp, sizeof(hist) - hp, "%sCMD%d:%u",
                           hp ? " " : "", i, hv[i]);
        }
    }
    hist[hp] = '\0';

    /* Raw bytes of frames we declined to answer — the only way to tell a real
     * command from data that happened to frame. */
    static char ulog[256];
    rosco_sd_get_frame_log(ulog, sizeof(ulog));

    static char tlog[128];
    rosco_sd_get_txn_log(tlog, sizeof(tlog));

    static char llog[256];
    rosco_sd_get_lba_log(llog, sizeof(llog));

    static char xlog[96];
    rosco_sd_get_tx_log(xlog, sizeof(xlog));
    sd_image_stats_t st;
    sd_image_get_stats(&st);

    static char json[1536];   /* static: ~1.7KB of buffers here, inside an lwIP
                               * callback on core0's stack, and the JSON with
                               * hist+frames+txns+lbas no longer fits 768. */
    snprintf(json, sizeof(json),
             "{\"state\":\"running\","
             "\"image\":\"%s\","
             "\"image_blocks\":%lu,"
             "\"image_kb\":%lu,"
             "\"blocks_served\":%lu,"
             "\"blocks_written\":%lu,\"write_errors\":%lu,"
             "\"swap_pending\":%s,"
             "\"uptime_s\":%lu,"
             "\"wd_reboots\":%lu,\"wd_stalled_core\":%lu,"
             "\"wifi_reconnects\":%lu,"
             "\"reset_idle_high\":%s,"
             "\"pio\":{\"deassert_pc\":%u,\"deassert_txlvl\":%u,"
             "\"midbyte_deasserts\":%lu,"
             "\"miso_park_retries\":%lu,\"miso_park_failed\":%lu},"
             "\"wifi_rssi\":%d,"
             "\"sd_present\":%s,"
             "\"emulator_running\":%s,"
             "\"wire\":{\"cs\":%lu,\"rx\":%lu,\"tx\":%lu,\"cmds\":%lu,"
             "\"blocks\":%lu,\"unknown\":%lu,\"badend\":%lu,"
             "\"rderr\":%lu,\"byteaddr\":%lu,\"last_cmd\":%u,\"hist\":\"%s\","
             "\"last_frames\":\"%s\","
             "\"txns\":\"%s\",\"lbas\":\"%s\",\"tx\":\"%s\"}}",
             SD_IMAGE_PATH,
             (unsigned long)blocks,
             (unsigned long)(blocks / 2u),
             (unsigned long)st.blocks_served,
             (unsigned long)st.blocks_written,
             (unsigned long)st.write_errors,
             sd_image_swap_pending() ? "true" : "false",
             (unsigned long)uptime_s,
             (unsigned long)rosco_wd_reboots(),
             (unsigned long)rosco_wd_last_core(),
             (unsigned long)wifi_reconnects,
             rosco_sd_reset_level() ? "true" : "false",
             (unsigned)pio_pc, (unsigned)pio_txlvl,
             (unsigned long)pio_midbyte,
             (unsigned long)park_retries, (unsigned long)park_failed,
             rssi,
             sd_is_present() ? "true" : "false",
             rosco_sd_is_running() ? "true" : "false",
             (unsigned long)w_cs, (unsigned long)w_rx, (unsigned long)w_tx,
             (unsigned long)w_cmds, (unsigned long)w_blocks,
             (unsigned long)w_unknown, (unsigned long)w_badend,
             (unsigned long)w_rderr, (unsigned long)w_byteaddr,
             (unsigned)w_last, hist, ulog, tlog, llog, xlog);

    send_json(tpcb, conn, "200 OK", json);
}

// ---------------------------------------------------------------------------
// POST /reset - Trigger FPGA reset via inter-core FIFO
// ---------------------------------------------------------------------------

static void handle_post_reset(struct tcp_pcb *tpcb, http_conn_t *conn) {
    // Parse JSON body for {"reload": true/false}
    bool reload = false;
    const char *r = strstr(conn->body_buf, "\"reload\"");
    if (r) {
        r += 8;
        // Skip to value
        while (*r == ' ' || *r == ':') r++;
        if (strncmp(r, "true", 4) == 0) {
            reload = true;
        }
    }

    (void)reload;
    printf("[HTTP] Image reload requested\n");

    /* This used to multicore_fifo_push_blocking() a reset command for the FPGA
     * boot sequencer. There is no FPGA on this branch and core1 never drains
     * that FIFO, so once it filled, core0 would block here forever and take the
     * web server down with it.
     *
     * The useful equivalent is reloading the disk image, which core1 performs
     * from its own loop once the bus is idle — never underneath a read. */
    sd_image_request_reload();

    send_json(tpcb, conn, "200 OK",
              "{\"ok\":true,\"action\":\"image reload queued\"}");
}

// ---------------------------------------------------------------------------
// POST /upload/fw - Multipart file upload, streamed to SD
// ---------------------------------------------------------------------------

static void upload_init(http_conn_t *conn) {
    conn->in_file_data = false;
    conn->file_bytes_written = 0;
    conn->boundary_found = false;
    conn->upload_filename_resolved = false;
    conn->upload_path[0] = '\0';

    if (!conn->upload_is_file) {
        // Firmware upload: fixed path with backup rotation
        if (sd_file_exists(FW_PATH_CURRENT)) {
            sd_delete_file(FW_PATH_BACKUP);
            sd_rename_file(FW_PATH_CURRENT, FW_PATH_BACKUP);
        }
        strncpy(conn->upload_path, FW_PATH_CURRENT,
                sizeof(conn->upload_path) - 1);
        conn->upload_path[sizeof(conn->upload_path) - 1] = '\0';
        conn->upload_filename_resolved = true;
        sd_write_file_start(conn->upload_path);
    }
    // For /upload/file we wait until we've seen the part headers, so we can
    // extract the original filename and route it to /bin/<filename>.
}

// Extract the filename from a multipart part's Content-Disposition header.
// buf must be a null-terminated string containing the part headers.
static bool extract_part_filename(const char *buf, char *out, uint32_t out_cap) {
    const char *cd = buf;
    // Case-insensitive search for "filename="
    while (*cd) {
        if ((cd[0] == 'f' || cd[0] == 'F') &&
            strncasecmp(cd, "filename=", 9) == 0) {
            const char *p = cd + 9;
            if (*p == '"') p++;
            // Copy basename only (strip any path components)
            const char *last_slash = NULL;
            for (const char *s = p; *s && *s != '"' && *s != '\r' &&
                                    *s != '\n' && *s != ';'; s++) {
                if (*s == '/' || *s == '\\') last_slash = s;
            }
            const char *start = last_slash ? (last_slash + 1) : p;
            uint32_t i = 0;
            while (*start && *start != '"' && *start != '\r' &&
                   *start != '\n' && *start != ';' && i < out_cap - 1) {
                out[i++] = *start++;
            }
            out[i] = '\0';
            return i > 0;
        }
        cd++;
    }
    return false;
}

static void upload_process_data(struct tcp_pcb *tpcb, http_conn_t *conn,
                                 const uint8_t *data, uint32_t len) {
    (void)tpcb;

    // Simple multipart parser:
    // 1. Find first boundary (skip preamble)
    // 2. Find blank line after part headers (file data starts after \r\n\r\n)
    // 3. Stream file data until final boundary "--boundary--"
    //
    // This is a minimal parser -- handles the common case of a single file
    // upload from a browser form. Not a general-purpose multipart decoder.

    uint32_t pos = 0;

    while (pos < len) {
        if (!conn->boundary_found) {
            // Scan for first boundary
            const char *found = memmem(data + pos, len - pos,
                                       conn->boundary, strlen(conn->boundary));
            if (found) {
                conn->boundary_found = true;
                pos = (uint32_t)(found - (const char *)data) +
                      (uint32_t)strlen(conn->boundary);
                // Skip past \r\n after boundary
                if (pos + 1 < len && data[pos] == '\r' && data[pos+1] == '\n') {
                    pos += 2;
                }
            } else {
                // No boundary yet, discard
                return;
            }
        }

        if (!conn->in_file_data) {
            // Scan for end of part headers (\r\n\r\n)
            const char *hdr_end = memmem(data + pos, len - pos, "\r\n\r\n", 4);
            if (hdr_end) {
                // If this is a /upload/file request, resolve the filename
                // from the part's Content-Disposition header.
                if (conn->upload_is_file && !conn->upload_filename_resolved) {
                    // Temporarily null-terminate the part headers so we can
                    // scan with string functions. The bytes at hdr_end (\r)
                    // will be restored implicitly since we advance past them.
                    char hdrs[256];
                    uint32_t hdr_len =
                        (uint32_t)(hdr_end - (const char *)(data + pos));
                    if (hdr_len >= sizeof(hdrs)) hdr_len = sizeof(hdrs) - 1;
                    memcpy(hdrs, data + pos, hdr_len);
                    hdrs[hdr_len] = '\0';

                    char filename[64];
                    if (!extract_part_filename(hdrs, filename, sizeof(filename))) {
                        strncpy(filename, "unnamed.bin", sizeof(filename) - 1);
                        filename[sizeof(filename) - 1] = '\0';
                    }
                    if (conn->upload_to_image) {
                        /* Straight into the image: FatFs has it mounted as
                         * drive 1, so the same write calls work — the path is
                         * the only difference. But the card belongs to core1,
                         * so it has to be borrowed first. */
                        if (!conn->holds_card_lease) {
                            if (!sd_image_lease_acquire(5000)) {
                                printf("[HTTP] could not borrow the card from "
                                       "core1; is rosco mid-read?\n");
                                conn->upload_path[0] = '\0';
                                goto upload_target_done;
                            }
                            conn->holds_card_lease = true;
                        }
                        /* ?dir=NAME: into that folder of the image, made
                         * if it is not there yet. */
                        int d = image_dir_param(conn);
                        if (d < 0) {
                            printf("[HTTP] invalid ?dir= for an image upload\n");
                            conn->upload_path[0] = '\0';
                            goto upload_target_done;
                        }
                        if (d > 0) {
                            char dir[32];
                            snprintf(dir, sizeof(dir), "%s/%s", IMG_DISK_PATH,
                                     conn->image_dir);
                            FRESULT fr = f_mkdir(dir);
                            if (fr != FR_OK && fr != FR_EXIST) {
                                printf("[HTTP] mkdir %s failed: %d\n", dir,
                                       (int)fr);
                                conn->upload_path[0] = '\0';
                                goto upload_target_done;
                            }
                            snprintf(conn->upload_path,
                                     sizeof(conn->upload_path), "%s/%s/%s",
                                     IMG_DISK_PATH, conn->image_dir, filename);
                        } else {
                            snprintf(conn->upload_path,
                                     sizeof(conn->upload_path), "%s/%s",
                                     IMG_DISK_PATH, filename);
                        }
                        sd_write_file_start(conn->upload_path);
                        conn->upload_filename_resolved = true;
                        printf("[HTTP] Uploading into the image: %s\n",
                               conn->upload_path);
                        goto upload_target_done;
                    }
                    snprintf(conn->upload_path, sizeof(conn->upload_path),
                             "%s%s", BIN_DIR, filename);
                    sd_write_file_start(conn->upload_path);
                    conn->upload_filename_resolved = true;
                    printf("[HTTP] Uploading to %s\n", conn->upload_path);
                upload_target_done: ;
                }
                pos = (uint32_t)(hdr_end - (const char *)data) + 4;
                conn->in_file_data = true;
            } else {
                // Headers not complete yet, wait for more data
                return;
            }
        }

        if (conn->in_file_data) {
            // Write file data, but watch for final boundary
            // The final boundary is "\r\n--boundary--"
            uint32_t remaining = len - pos;

            // Check if final boundary is in this chunk
            char end_marker[80];
            snprintf(end_marker, sizeof(end_marker), "\r\n--%s--", conn->boundary);
            size_t em_len = strlen(end_marker);

            const char *end_pos = memmem(data + pos, remaining,
                                          end_marker, em_len);
            if (end_pos) {
                // Write data up to the boundary
                uint32_t write_len = (uint32_t)(end_pos - (const char *)(data + pos));
                if (write_len > 0) {
                    sd_write_file_chunk(data + pos, write_len);
                    conn->file_bytes_written += write_len;
                }
                conn->in_file_data = false;
                return;
            }

            // No end boundary -- but it might span across chunks.
            // Hold back the last em_len bytes to avoid writing partial boundary.
            uint32_t safe_len = remaining;
            if (safe_len > em_len) {
                safe_len -= (uint32_t)em_len;
            } else {
                // Very small chunk, hold it all back
                // (This is a simplification -- a production parser would
                //  buffer the tail. For firmware files >4KB this is fine.)
                safe_len = 0;
            }

            if (safe_len > 0) {
                sd_write_file_chunk(data + pos, safe_len);
                conn->file_bytes_written += safe_len;
            }
            return;
        }
    }
}

static void upload_finish(struct tcp_pcb *tpcb, http_conn_t *conn) {
    sd_write_file_finish();

    if (conn->holds_card_lease) {
        /* Hand the card back FIRST, then ask core1 to re-read the directory.
         * Refreshing here would parse the image on core0, and worse, would do
         * it while the lease is still held — block reads fail by design in
         * that window, so the listing came back empty and cached that. */
        sd_image_lease_release();
        conn->holds_card_lease = false;
        sd_image_request_listing_refresh();
        printf("[HTTP] image updated; reset rosco for it to see the change\n");
    }

    char json[192];
    if (conn->upload_is_file) {
        char escaped[128];
        json_escape_into(escaped, sizeof(escaped), conn->upload_path);
        snprintf(json, sizeof(json),
                 "{\"ok\":true,\"size\":%lu,\"path\":\"%s\"}",
                 (unsigned long)conn->file_bytes_written, escaped);
    } else {
        snprintf(json, sizeof(json),
                 "{\"ok\":true,\"size\":%lu,\"name\":\"current.bin\"}",
                 (unsigned long)conn->file_bytes_written);
    }

    printf("[HTTP] Upload complete: %lu bytes -> %s\n",
           (unsigned long)conn->file_bytes_written,
           conn->upload_path[0] ? conn->upload_path : "(none)");

    send_json(tpcb, conn, "200 OK", json);
}

// Unused -- upload goes through streaming path, but keep for routing fallback
static void handle_post_upload(struct tcp_pcb *tpcb, http_conn_t *conn,
                                const uint8_t *body, uint32_t body_len) {
    (void)body;
    (void)body_len;
    send_json(tpcb, conn, "400 Bad Request",
              "{\"ok\":false,\"error\":\"upload not streamed\"}");
}

// ---------------------------------------------------------------------------
// 404 handler
// ---------------------------------------------------------------------------

static void handle_not_found(struct tcp_pcb *tpcb, http_conn_t *conn) {
    send_json(tpcb, conn, "404 Not Found",
              "{\"error\":\"not found\"}");
}

// ---------------------------------------------------------------------------
// JSON helpers
// ---------------------------------------------------------------------------

// Escape a null-terminated string into a JSON string value (no surrounding
// quotes). Handles the minimum required set: ", \, and control chars.
/* Read ?dir=NAME from the request line into conn->image_dir: a single
 * folder of the disk image, one to 8 letters, digits, '_' or '-' (an 8.3
 * name, so the rosco side sees the same name). Returns 1 if given, 0 if
 * not, -1 if it is not a valid name. */
static int image_dir_param(http_conn_t *conn) {
    conn->image_dir[0] = '\0';
    const char *eol = strchr(conn->headers, '\r');
    const char *q = strchr(conn->headers, '?');
    if (!q || (eol && q > eol))
        return 0;
    const char *p = q;
    while ((p = strstr(p, "dir=")) != NULL && (!eol || p < eol)) {
        if (p[-1] == '?' || p[-1] == '&')
            break;
        p += 4;
    }
    if (!p || (eol && p >= eol))
        return 0;
    p += 4;
    int i = 0;
    while (*p && *p != ' ' && *p != '&' && *p != '\r') {
        char c = *p++;
        bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                  (c >= '0' && c <= '9') || c == '_' || c == '-';
        if (!ok || i >= 8) {
            conn->image_dir[0] = '\0';
            return -1;
        }
        conn->image_dir[i++] = c;
    }
    conn->image_dir[i] = '\0';
    return i ? 1 : 0;
}

static void json_escape_into(char *dst, uint32_t dst_cap, const char *src) {
    uint32_t i = 0;
    if (dst_cap == 0) return;
    while (*src && i + 7 < dst_cap) {  // reserve room for \uXXXX + NUL
        unsigned char c = (unsigned char)*src++;
        if (c == '"' || c == '\\') {
            dst[i++] = '\\';
            dst[i++] = (char)c;
        } else if (c == '\n') { dst[i++] = '\\'; dst[i++] = 'n'; }
          else if (c == '\r') { dst[i++] = '\\'; dst[i++] = 'r'; }
          else if (c == '\t') { dst[i++] = '\\'; dst[i++] = 't'; }
          else if (c == '\b') { dst[i++] = '\\'; dst[i++] = 'b'; }
          else if (c == '\f') { dst[i++] = '\\'; dst[i++] = 'f'; }
          else if (c < 0x20) {
            i += (uint32_t)snprintf(dst + i, dst_cap - i, "\\u%04x", c);
        } else {
            dst[i++] = (char)c;
        }
    }
    dst[i] = '\0';
}

// Escape a byte buffer (not necessarily null-terminated) into a JSON string
// value. Non-printable bytes become \u00XX escapes so arbitrary binary
// serial output can be transported safely in JSON.
static void json_escape_bytes_into(char *dst, uint32_t dst_cap,
                                    const uint8_t *src, uint32_t src_len) {
    uint32_t i = 0;
    if (dst_cap == 0) return;
    for (uint32_t s = 0; s < src_len && i + 7 < dst_cap; s++) {
        unsigned char c = src[s];
        if (c == '"' || c == '\\') {
            dst[i++] = '\\';
            dst[i++] = (char)c;
        } else if (c == '\n') { dst[i++] = '\\'; dst[i++] = 'n'; }
          else if (c == '\r') { dst[i++] = '\\'; dst[i++] = 'r'; }
          else if (c == '\t') { dst[i++] = '\\'; dst[i++] = 't'; }
          else if (c >= 0x20 && c < 0x7f) {
            dst[i++] = (char)c;
        } else {
            i += (uint32_t)snprintf(dst + i, dst_cap - i, "\\u%04x", c);
        }
    }
    dst[i] = '\0';
}

// Extract a JSON string value for the given key into out. Lightweight and
// not a full JSON parser -- expects: "key":"value" with no escape sequences
// inside the value. Returns true if the key was found.
static bool json_extract_string(const char *json, const char *key,
                                 char *out, uint32_t out_cap) {
    if (out_cap == 0) return false;
    out[0] = '\0';

    char needle[48];
    snprintf(needle, sizeof(needle), "\"%s\"", key);
    const char *k = strstr(json, needle);
    if (!k) return false;
    k += strlen(needle);
    while (*k == ' ' || *k == ':' || *k == '\t') k++;
    if (*k != '"') return false;
    k++;

    uint32_t i = 0;
    while (*k && *k != '"' && i < out_cap - 1) {
        if (*k == '\\' && k[1]) {
            // Minimal unescape for \\ \" \n \r \t
            char c = k[1];
            switch (c) {
                case 'n': out[i++] = '\n'; break;
                case 'r': out[i++] = '\r'; break;
                case 't': out[i++] = '\t'; break;
                default:  out[i++] = c;    break;
            }
            k += 2;
        } else {
            out[i++] = *k++;
        }
    }
    out[i] = '\0';
    return true;
}

// ---------------------------------------------------------------------------
// T027 - GET /serial : drain serial-bridge buffer and return as JSON
//
// NOTE: Server-Sent Events require a long-lived TCP connection, which is
// awkward under lwIP's raw TCP callback model (no thread to block in). We
// ship a simplified polling endpoint instead: each GET /serial returns the
// serial bytes currently buffered as a single JSON object. Clients poll
// this endpoint (e.g. every 250 ms) to stream output. The path/content-type
// remain SSE-compatible so a future upgrade can evolve in place.
// ---------------------------------------------------------------------------

static void handle_get_serial(struct tcp_pcb *tpcb, http_conn_t *conn) {
    static uint8_t buf[512];
    int n = serial_bridge_read(buf, (int)sizeof(buf));
    if (n < 0) n = 0;

    // Worst case: every byte becomes \u00XX = 6 chars. 512 * 6 = 3072.
    // Keep these static to avoid blowing the core-0 stack on Pico W.
    static char escaped[3200];
    static char json[4096];
    json_escape_bytes_into(escaped, sizeof(escaped), buf, (uint32_t)n);

    snprintf(json, sizeof(json),
             "{\"text\":\"%s\",\"bytes\":%d}",
             escaped, n);
    send_json(tpcb, conn, "200 OK", json);
}

// ---------------------------------------------------------------------------
// T027 - POST /serial : send text toward the FPGA
//
// Currently logs the request and acknowledges. No SPI SERIAL_TX command is
// defined yet; actually delivering bytes to FemtoRV would require either
// wiring the Pico UART TX to the FPGA's UART RX or extending the mailbox
// SPI protocol. Scope note is intentional -- see CLAUDE.md roadmap.
// ---------------------------------------------------------------------------

static void handle_post_serial(struct tcp_pcb *tpcb, http_conn_t *conn) {
    char text[256];
    if (json_extract_string(conn->body_buf, "text", text, sizeof(text))) {
        printf("[HTTP] POST /serial text=\"%s\" (not wired to FPGA yet)\n",
               text);
    } else {
        printf("[HTTP] POST /serial: no 'text' field\n");
    }
    // Always ack -- client has no way to act on failure right now.
    send_json(tpcb, conn, "200 OK", "{\"ok\":true}");
}

// ---------------------------------------------------------------------------
// T030 - GET /files : list a directory (default /bin/)
// ---------------------------------------------------------------------------

static void handle_get_files(struct tcp_pcb *tpcb, http_conn_t *conn) {
    // Path parsing stops at '?', so the query string is in conn->headers on
    // the first line. Re-scan the request line for "path=".
    char path[64];
    strncpy(path, BIN_DIR, sizeof(path) - 1);
    path[sizeof(path) - 1] = '\0';

    const char *q = strchr(conn->headers, '?');
    const char *end_of_line = strchr(conn->headers, '\r');
    if (q && (!end_of_line || q < end_of_line)) {
        const char *pk = strstr(q, "path=");
        if (pk && (!end_of_line || pk < end_of_line)) {
            pk += 5;
            uint32_t i = 0;
            while (*pk && *pk != ' ' && *pk != '&' && *pk != '\r' &&
                   i < sizeof(path) - 1) {
                path[i++] = *pk++;
            }
            path[i] = '\0';
        }
    }

    // List up to 64 entries
    #define LIST_MAX 64
    static char     names[LIST_MAX][24];
    static uint32_t sizes[LIST_MAX];
    static bool     is_dir[LIST_MAX];

    int count = sd_list_dir(path, names, sizes, is_dir, LIST_MAX, 0);
    if (count < 0) count = 0;

    // Build JSON. Worst-case: 64 entries * ~60 chars = 3840 + overhead.
    static char json[4608];
    uint32_t off = 0;
    char esc_path[96];
    json_escape_into(esc_path, sizeof(esc_path), path);
    off += (uint32_t)snprintf(json + off, sizeof(json) - off,
                              "{\"path\":\"%s\",\"files\":[", esc_path);
    for (int i = 0; i < count; i++) {
        char esc_name[56];
        json_escape_into(esc_name, sizeof(esc_name), names[i]);
        off += (uint32_t)snprintf(json + off, sizeof(json) - off,
                                  "%s{\"name\":\"%s\",\"size\":%lu,"
                                  "\"is_dir\":%s}",
                                  i == 0 ? "" : ",",
                                  esc_name,
                                  (unsigned long)sizes[i],
                                  is_dir[i] ? "true" : "false");
        if (off + 64 >= sizeof(json)) break;  // safety
    }
    snprintf(json + off, sizeof(json) - off, "]}");
    send_json(tpcb, conn, "200 OK", json);
}

// ---------------------------------------------------------------------------
// T030 - DELETE /files/:name : delete a file from /bin/
// ---------------------------------------------------------------------------

static void handle_delete_file(struct tcp_pcb *tpcb, http_conn_t *conn) {
    // path is "/files/<name>"
    const char *name = conn->path + 7;
    if (*name == '\0') {
        send_json(tpcb, conn, "400 Bad Request",
                  "{\"ok\":false,\"error\":\"missing name\"}");
        return;
    }

    // Reject path separators or parent-directory references for safety.
    for (const char *c = name; *c; c++) {
        if (*c == '/' || *c == '\\' ||
            (*c == '.' && c[1] == '.')) {
            send_json(tpcb, conn, "400 Bad Request",
                      "{\"ok\":false,\"error\":\"invalid name\"}");
            return;
        }
    }

    char full_path[96];
    snprintf(full_path, sizeof(full_path), "%s%s", BIN_DIR, name);

    if (!sd_file_exists(full_path)) {
        send_json(tpcb, conn, "404 Not Found",
                  "{\"ok\":false,\"error\":\"not found\"}");
        return;
    }

    if (sd_delete_file(full_path)) {
        printf("[HTTP] Deleted %s\n", full_path);
        send_json(tpcb, conn, "200 OK", "{\"ok\":true}");
    } else {
        send_json(tpcb, conn, "500 Internal Server Error",
                  "{\"ok\":false,\"error\":\"delete failed\"}");
    }
}

// ---------------------------------------------------------------------------
// T034 - GET /config : return hostname/ssid from wifi.cfg (password omitted)
// ---------------------------------------------------------------------------

static void handle_get_config(struct tcp_pcb *tpcb, http_conn_t *conn) {
    char ssid[64]     = {0};
    char password[64] = {0};
    char hostname[64] = {0};
    (void)password;  // intentionally not returned

    /* HAZARD: this reads the SD card from core0 while core1 may be serving
     * blocks from it, and FatFs is built with FF_FS_REENTRANT = 0. Reachable
     * only when someone opens the config page, and harmless while rosco is
     * idle, but it is a real race under load. Fixing it properly needs core0
     * to request card access and core1 to grant it between transactions (the
     * same bus-idle test sd_image_service() already uses for image swaps).
     * Not done yet. See specs/006-rosco-sd-emulator/research.md. */
    sd_read_wifi_config(ssid, password, hostname);

    char esc_host[96], esc_ssid[96];
    json_escape_into(esc_host, sizeof(esc_host), hostname);
    json_escape_into(esc_ssid, sizeof(esc_ssid), ssid);

    char json[768];
    snprintf(json, sizeof(json),
             "{\"hostname\":\"%s\",\"ssid\":\"%s\","
             "\"fw_boot\":\"current.bin\"}",
             esc_host, esc_ssid);
    send_json(tpcb, conn, "200 OK", json);
}

// ---------------------------------------------------------------------------
// T034 - POST /config : write /wifi.cfg with hostname/ssid/password.
//
// wifi.cfg format (matches sd_read_wifi_config parser):
//   ssid=...
//   password=...
//   hostname=...
// ---------------------------------------------------------------------------

static void handle_post_config(struct tcp_pcb *tpcb, http_conn_t *conn) {
    char hostname[64] = {0};
    char ssid[64]     = {0};
    char password[64] = {0};

    bool have_host = json_extract_string(conn->body_buf, "hostname",
                                          hostname, sizeof(hostname));
    bool have_ssid = json_extract_string(conn->body_buf, "ssid",
                                          ssid, sizeof(ssid));
    bool have_pw   = json_extract_string(conn->body_buf, "password",
                                          password, sizeof(password));

    if (!have_host && !have_ssid && !have_pw) {
        send_json(tpcb, conn, "400 Bad Request",
                  "{\"ok\":false,\"error\":\"no fields\"}");
        return;
    }

    // If any field was omitted, keep the existing value.
    char old_ssid[64] = {0}, old_pw[64] = {0}, old_host[64] = {0};
    /* HAZARD: this reads the SD card from core0 while core1 may be serving
     * blocks from it, and FatFs is built with FF_FS_REENTRANT = 0. Reachable
     * only when someone opens the config page, and harmless while rosco is
     * idle, but it is a real race under load. Fixing it properly needs core0
     * to request card access and core1 to grant it between transactions (the
     * same bus-idle test sd_image_service() already uses for image swaps).
     * Not done yet. See specs/006-rosco-sd-emulator/research.md. */
    sd_read_wifi_config(old_ssid, old_pw, old_host);
    if (!have_host) strncpy(hostname, old_host, sizeof(hostname) - 1);
    if (!have_ssid) strncpy(ssid,     old_ssid, sizeof(ssid) - 1);
    if (!have_pw)   strncpy(password, old_pw,   sizeof(password) - 1);

    // Build file contents
    char contents[320];
    int n = snprintf(contents, sizeof(contents),
                     "ssid=%s\npassword=%s\nhostname=%s\n",
                     ssid, password, hostname);
    if (n <= 0 || n >= (int)sizeof(contents)) {
        send_json(tpcb, conn, "500 Internal Server Error",
                  "{\"ok\":false,\"error\":\"config too large\"}");
        return;
    }

    if (sd_write_file_start(WIFI_CFG_PATH) != 0) {
        send_json(tpcb, conn, "500 Internal Server Error",
                  "{\"ok\":false,\"error\":\"sd write open failed\"}");
        return;
    }
    if (sd_write_file_chunk((const uint8_t *)contents, (uint32_t)n) < 0) {
        sd_write_file_finish();
        send_json(tpcb, conn, "500 Internal Server Error",
                  "{\"ok\":false,\"error\":\"sd write failed\"}");
        return;
    }
    if (sd_write_file_finish() != 0) {
        send_json(tpcb, conn, "500 Internal Server Error",
                  "{\"ok\":false,\"error\":\"sd close failed\"}");
        return;
    }

    printf("[HTTP] Wrote %s (ssid=%s, hostname=%s)\n",
           WIFI_CFG_PATH, ssid, hostname);

    send_json(tpcb, conn, "200 OK",
              "{\"ok\":true,\"reboot_required\":true}");
}

// ---------------------------------------------------------------------------
// Response helpers
// ---------------------------------------------------------------------------

static void send_pending(struct tcp_pcb *tpcb, http_conn_t *conn) {
    while (conn->send_remaining > 0) {
        u16_t space = tcp_sndbuf(tpcb);
        if (space == 0) {
            break;                 /* resumes from http_sent_cb() */
        }

        /* Keep each write well inside lwIP's 4000-byte heap: TCP_WRITE_FLAG_COPY
         * allocates the pbuf from it, and other connections draw on it too. */
        u16_t chunk = (conn->send_remaining > space)
                          ? space : (u16_t)conn->send_remaining;
        if (chunk > 1024) {
            chunk = 1024;
        }

        err_t err = tcp_write(tpcb, conn->send_ptr, chunk, TCP_WRITE_FLAG_COPY);
        if (err != ERR_OK) {
            /* Out of buffers for now. Not fatal and not silent: come back when
             * the peer acknowledges something. */
            if (err != ERR_MEM) {
                printf("[HTTP] tcp_write failed: %d\n", (int)err);
                conn->send_remaining = 0;
            }
            break;
        }

        conn->send_ptr       += chunk;
        conn->send_remaining -= chunk;
    }

    tcp_output(tpcb);
}

static void send_response(struct tcp_pcb *tpcb, http_conn_t *conn,
                           const char *status, const char *content_type,
                           const char *body, uint32_t body_len) {
    char hdr[256];
    int hdr_len = snprintf(hdr, sizeof(hdr),
                           "HTTP/1.1 %s\r\n"
                           "Content-Type: %s\r\n"
                           "Content-Length: %lu\r\n"
                           "Connection: close\r\n"
                           "Access-Control-Allow-Origin: *\r\n"
                           "\r\n",
                           status, content_type,
                           (unsigned long)body_len);

    conn->phase = CONN_DONE;

    err_t err = tcp_write(tpcb, hdr, (u16_t)hdr_len, TCP_WRITE_FLAG_COPY);
    if (err != ERR_OK) {
        printf("[HTTP] header write failed: %d\n", (int)err);
        conn->send_ptr = NULL;
        conn->send_remaining = 0;
        tcp_output(tpcb);
        return;
    }

    /*
     * The body is written in chunks rather than one call. This used to be a
     * single tcp_write whose return value was discarded, on the assumption
     * that every response fit in one segment. A 3.7KB page does not fit in a
     * 4000-byte lwIP heap, so the header went out with a Content-Length the
     * body never followed, and the browser rendered a blank page with no error
     * anywhere to explain it.
     *
     * Bodies must be stable until fully sent. Every caller passes either a
     * string literal or a static buffer that lives at least until the next
     * request, which holds because responses complete before the next one is
     * parsed on this single-threaded stack.
     */
    conn->send_ptr       = body;
    conn->send_remaining = body_len;

    send_pending(tpcb, conn);
}

static void send_json(struct tcp_pcb *tpcb, http_conn_t *conn,
                       const char *status, const char *json) {
    send_response(tpcb, conn, status, "application/json",
                  json, (uint32_t)strlen(json));
}

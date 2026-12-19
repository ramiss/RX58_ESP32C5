// SPDX-License-Identifier: GPL-3.0-only
//
// Firmware update over Wi-Fi: see updater.h. The owner's own code (nothing
// from C5VRX / esp-sdr).
//
// While update mode runs, the RX5808 bus keeps working: writes are stored,
// reads answer, and INFO (block 0) reports mode 4 (MODE_UPDATE) with the
// update's state in byte 10 and its progress in bytes 12-13 (datasheet 7.5,
// 9.1). Other blocks are empty. The RSSI pin holds the no-signal level.

#include "updater.h"
#include "dlboot.h"
#include "receiver.h"
#include "regs.h"
#include "rssi_out.h"
#include "rx5808_bus.h"

#include <stdio.h>
#include <string.h>

#include "driver/usb_serial_jtag.h"
#include "esp_app_desc.h"
#include "esp_app_format.h"
#include "esp_attr.h"
#include "esp_event.h"
#include "esp_http_server.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include "nvs.h"
#include "nvs_flash.h"

#define RTC_MAGIC   0x55AD0A7Eu
#define RTC_MAGIC_BUS 0x55ADB108u
#define NVS_NS      "updater"
#define NVS_KEY     "boots"
#define FW_FILE     "RX58_ESP32C5-firmware.bin"

// INFO byte 10 in update mode.
enum { ST_WAITING = UPD_WAITING, ST_CONNECTED = UPD_CONNECTED, ST_RECEIVING = UPD_RECEIVING,
       ST_VERIFYING = UPD_VERIFYING, ST_DONE = UPD_DONE, ST_ERROR = UPD_ERROR };

// Survives esp_restart(): the request from the last run.
static RTC_NOINIT_ATTR uint32_t s_rtc_request;

static volatile uint8_t s_state = ST_WAITING;
static volatile uint16_t s_progress;           // 0-1000
static volatile int s_clients;
static volatile bool s_busy;                   // an upload is running
static volatile int64_t s_last_activity_us;
static volatile int64_t s_restart_at_us;       // 0 = none
static bool s_valid_done;
static uint8_t s_buf[4096] __attribute__((aligned(4)));

// ---------------------------------------------------------------- boot side

static esp_err_t nvs_init(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        err = nvs_flash_erase();
        if (err == ESP_OK) err = nvs_flash_init();
    }
    return err;
}

static void store_boots(uint8_t n)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) return;
    if (nvs_set_u8(h, NVS_KEY, n) == ESP_OK) (void)nvs_commit(h);
    nvs_close(h);
}

static void clear_boots_task(void *arg)
{
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(UPDATER_QUICK_BOOT_S * 1000));
    store_boots(0);
    vTaskDelete(NULL);
}

bool updater_bus_requested(void)
{
    return esp_reset_reason() == ESP_RST_SW && s_rtc_request == RTC_MAGIC_BUS;
}

bool updater_boot_check(void)
{
    const esp_reset_reason_t why = esp_reset_reason();
    const bool requested = why == ESP_RST_SW && s_rtc_request == RTC_MAGIC;
    s_rtc_request = 0;
    if (nvs_init() != ESP_OK) return requested;
    // Only power-on and the reset pin count (the XIAO's RESET button is
    // CHIP_PU, a power-on reset). Brown-outs, crashes and software restarts
    // start the count again, so a brown-out loop never lands here.
    const bool counts = why == ESP_RST_POWERON || why == ESP_RST_EXT;
    uint8_t n = 0;
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        (void)nvs_get_u8(h, NVS_KEY, &n);
        nvs_close(h);
    }
    const uint8_t was = n;
    n = counts && n < 255 ? n + 1 : 0;
    const bool quick = n >= UPDATER_QUICK_BOOTS;
    if (quick || requested) n = 0;
    if (n != was) store_boots(n);
    if (n) xTaskCreate(clear_boots_task, "bootcount", 3072, NULL, 2, NULL);
    if (quick) printf("OK update mode: %d quick restarts\n", UPDATER_QUICK_BOOTS);
    return requested || quick;
}

void updater_restart_into(bool bus)
{
    printf("OK %s mode: restarting into it\n", bus ? "bus-update" : "update");
    fflush(stdout);
    vTaskDelay(pdMS_TO_TICKS(20));
    s_rtc_request = bus ? RTC_MAGIC_BUS : RTC_MAGIC;
    esp_restart();
}

void updater_mark_valid(void)
{
    if (s_valid_done) return;
    s_valid_done = true;
    esp_ota_img_states_t st;
    if (esp_ota_get_state_partition(esp_ota_get_running_partition(), &st) == ESP_OK &&
        st == ESP_OTA_IMG_PENDING_VERIFY) {
        if (esp_ota_mark_app_valid_cancel_rollback() == ESP_OK) printf("OK update: new firmware confirmed\n");
    }
}

// ------------------------------------------------------------- bus: INFO

IRAM_ATTR uint16_t updater_crc16(const uint8_t *p, size_t n)
{
    // CRC-16/CCITT-FALSE, as the receiver's blocks (datasheet 8).
    uint16_t c = 0xffff;
    while (n--) {
        c ^= (uint16_t)(*p++) << 8;
        for (int b = 0; b < 8; ++b) c = (c & 0x8000) ? (uint16_t)((c << 1) ^ 0x1021) : (uint16_t)(c << 1);
    }
    return c;
}

IRAM_ATTR size_t updater_info_block(uint8_t *b, uint8_t state, uint16_t progress)
{
    size_t i = 0;
    b[i++] = 0xC5;
    b[i++] = (REGS_IDENTIFY >> 8) & 0xfu;
    b[i++] = REGS_IDENTIFY & 0xffu;
    b[i++] = CAP_MULTI | CAP_FAST_READ | CAP_READ_BACK | CAP_UPDATE | CAP_SCAN | CAP_BUS_UPDATE;
    b[i++] = RX_FW_VERSION & 0xffu;
    b[i++] = RX_FW_VERSION >> 8;
    b[i++] = MODE_UPDATE;
    b[i++] = 0x02;                       // flags: RSSI not valid
    b[i++] = 0;                          // frequency: none
    b[i++] = 0;
    b[i++] = state;
    b[i++] = 0;                          // gain: none
    b[i++] = (uint8_t)progress;
    b[i++] = (uint8_t)(progress >> 8);
    const uint16_t c = updater_crc16(b, i);
    b[i++] = (uint8_t)c;
    b[i++] = (uint8_t)(c >> 8);
    return i;
}

// Runs in the SPI interrupt (READ_SELECT).
static IRAM_ATTR size_t build_block(uint32_t select, uint8_t *b)
{
    if ((select & READ_BLOCK_MASK) != 0) return 0;
    return updater_info_block(b, s_state, s_progress);
}

// ------------------------------------------------------------------ Wi-Fi

static void touch(void) { s_last_activity_us = esp_timer_get_time(); }

static void wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg; (void)base; (void)data;
    if (id == WIFI_EVENT_AP_STACONNECTED) {
        s_clients++;
        if (s_state == ST_WAITING) s_state = ST_CONNECTED;
        touch();
    } else if (id == WIFI_EVENT_AP_STADISCONNECTED) {
        if (s_clients > 0) s_clients--;
        if (!s_clients && s_state == ST_CONNECTED) s_state = ST_WAITING;
    }
}

static esp_err_t wifi_ap_start(char *ssid, size_t ssid_size)
{
    esp_err_t err = nvs_init();
    if (err != ESP_OK) return err;
    err = esp_netif_init();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) return err;
    err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) return err;
    if (!esp_netif_create_default_wifi_ap()) return ESP_FAIL;
    const wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    if ((err = esp_wifi_init(&cfg)) != ESP_OK) return err;
    if ((err = esp_wifi_set_storage(WIFI_STORAGE_RAM)) != ESP_OK) return err;
    if ((err = esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event, NULL)) != ESP_OK) return err;

    uint8_t mac[6] = {0};
    (void)esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP);
    wifi_config_t wc = {0};
    snprintf(ssid, ssid_size, "RX58-%02X%02X", mac[4], mac[5]);
    strncpy((char *)wc.ap.ssid, ssid, sizeof wc.ap.ssid);
    wc.ap.ssid_len = (uint8_t)strlen(ssid);
    strncpy((char *)wc.ap.password, UPDATER_PASSWORD, sizeof wc.ap.password);
    // 2.4 GHz: every phone joins it, and it stays out of the 5.8 GHz race band.
    wc.ap.channel = 6;
    wc.ap.authmode = WIFI_AUTH_WPA2_PSK;
    wc.ap.max_connection = 1;
    if ((err = esp_wifi_set_mode(WIFI_MODE_AP)) != ESP_OK) return err;
    if ((err = esp_wifi_set_config(WIFI_IF_AP, &wc)) != ESP_OK) return err;
    return esp_wifi_start();
}

// Captive portal: every DNS A query answers 192.168.4.1, so phones open the
// page by themselves after joining.
static void dns_task(void *arg)
{
    (void)arg;
    const int s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons(53), .sin_addr.s_addr = htonl(INADDR_ANY)};
    if (s < 0 || bind(s, (struct sockaddr *)&a, sizeof a) != 0) {
        printf("ERR update: DNS server failed\n");
        if (s >= 0) close(s);
        vTaskDelete(NULL);
    }
    static uint8_t q[512];
    for (;;) {
        struct sockaddr_in from;
        socklen_t fl = sizeof from;
        const int n = recvfrom(s, q, sizeof q - 16, 0, (struct sockaddr *)&from, &fl);
        if (n < 12 || (q[2] & 0x80)) continue;            // too short, or a response
        int i = 12;                                        // the first question's name
        while (i < n && q[i] && !(q[i] & 0xc0)) i += q[i] + 1;
        if (i + 5 > n || q[i]) continue;
        const uint16_t qtype = (uint16_t)(q[i + 1] << 8 | q[i + 2]);
        int len = i + 5;                                   // name end, type, class
        q[2] = (uint8_t)(0x84 | (q[2] & 0x01));            // response, authoritative, keep RD
        q[3] = 0x80;                                       // RA, no error
        q[4] = 0; q[5] = 1;                                // one question
        q[6] = 0; q[7] = qtype == 1 ? 1 : 0;               // one answer for A queries
        q[8] = q[9] = q[10] = q[11] = 0;
        if (qtype == 1) {
            static const uint8_t ans[16] = {0xc0, 0x0c, 0, 1, 0, 1, 0, 0, 0, 60, 0, 4, 192, 168, 4, 1};
            memcpy(q + len, ans, sizeof ans);
            len += sizeof ans;
        }
        (void)sendto(s, q, len, 0, (struct sockaddr *)&from, fl);
    }
}

// ------------------------------------------------------------------- HTTP

static const char PAGE_HEAD[] =
    "<!DOCTYPE html><html><head><meta charset=utf-8>"
    "<meta name=viewport content='width=device-width,initial-scale=1'>"
    "<title>RX58_ESP32C5 update</title><style>"
    "body{font-family:sans-serif;max-width:32em;margin:2em auto;padding:0 1em;color:#222}"
    "#d{border:3px dashed #888;border-radius:1em;padding:2.5em 1em;text-align:center;margin:1em 0}"
    "#d.o{border-color:#06c;background:#eef5ff}label{color:#06c;text-decoration:underline;cursor:pointer}"
    "progress{width:100%;height:1.5em}button{margin-top:2em;padding:.5em 1em}"
    "</style></head><body><h1>RX58_ESP32C5</h1><p>Running firmware <b>";

static const char PAGE_TAIL[] =
    "</b>. Download <b>" FW_FILE "</b> from the release you want, then drop it below."
    " Not the merged image.</p>"
    "<div id=d>Drop the .bin file here<br>or <label>choose it"
    "<input type=file id=f accept=.bin hidden></label></div>"
    "<progress id=p max=100 value=0 hidden></progress><p id=m></p>"
    "<button id=c>Leave update mode</button>"
    "<script>"
    "var $=function(i){return document.getElementById(i)},d=$('d'),p=$('p'),m=$('m'),f=$('f'),c=$('c'),busy=0;"
    "function up(x){if(busy||!x)return;"
    "if(x.size>3145728){m.textContent='That file is too big to be the firmware. Use " FW_FILE ".';return}"
    "busy=1;p.hidden=0;p.value=0;m.textContent='Uploading '+x.name+' ...';"
    "var r=new XMLHttpRequest();r.open('POST','/update');"
    "r.upload.onprogress=function(e){if(e.lengthComputable)p.value=100*e.loaded/e.total};"
    "r.upload.onload=function(){m.textContent='Checking and saving ...'};"
    "r.onload=function(){busy=0;m.textContent=r.responseText;if(r.status==200){p.value=100;d.hidden=1;c.hidden=1}};"
    "r.onerror=function(){busy=0;m.textContent='Upload failed: the connection dropped. Try again.'};"
    "r.send(x)}"
    "f.onchange=function(){up(f.files[0])};"
    "d.ondragover=function(e){e.preventDefault();d.className='o'};"
    "d.ondragleave=function(){d.className=''};"
    "d.ondrop=function(e){e.preventDefault();d.className='';up(e.dataTransfer.files[0])};"
    "c.onclick=function(){if(busy)return;fetch('/cancel',{method:'POST'}).then(function(){"
    "m.textContent='Leaving update mode: the receiver restarts. You can disconnect.';d.hidden=1;c.hidden=1})};"
    "</script></body></html>";

static esp_err_t h_page(httpd_req_t *req)
{
    touch();
    httpd_resp_set_type(req, "text/html");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_send_chunk(req, PAGE_HEAD, HTTPD_RESP_USE_STRLEN);
    httpd_resp_send_chunk(req, esp_app_get_description()->version, HTTPD_RESP_USE_STRLEN);
    httpd_resp_send_chunk(req, PAGE_TAIL, HTTPD_RESP_USE_STRLEN);
    return httpd_resp_send_chunk(req, NULL, 0);
}

// Anything else (phones' connectivity checks): to the page.
static esp_err_t h_redirect(httpd_req_t *req)
{
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", "http://192.168.4.1/");
    return httpd_resp_send(req, NULL, 0);
}

static int recv_some(httpd_req_t *req, uint8_t *buf, size_t len)
{
    for (int tries = 0; tries < 3; ++tries) {
        const int n = httpd_req_recv(req, (char *)buf, len);
        if (n != HTTPD_SOCK_ERR_TIMEOUT) return n;
    }
    return -1;
}

// Read and drop the rest of a rejected upload, so the browser gets the reply.
static void drain(httpd_req_t *req, size_t left)
{
    while (left) {
        const int n = recv_some(req, s_buf, left < sizeof s_buf ? left : sizeof s_buf);
        if (n <= 0) return;
        left -= (size_t)n;
    }
}

static esp_err_t reply(httpd_req_t *req, const char *status, const char *msg)
{
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "text/plain");
    return httpd_resp_sendstr(req, msg);
}

static esp_err_t fail(httpd_req_t *req, const char *status, const char *msg)
{
    printf("ERR update: %s\n", msg);
    s_state = ST_ERROR;
    s_busy = false;
    touch();
    return reply(req, status, msg);
}

#define HEAD_BYTES (sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t) + sizeof(esp_app_desc_t))

// NULL if the start of the file is this firmware's application image.
const char *updater_check_image(const uint8_t *b, size_t n, size_t total)
{
    if (n < HEAD_BYTES) return "That file is too short to be firmware. Use " FW_FILE ".";
    const esp_image_header_t *h = (const esp_image_header_t *)b;
    if (h->magic != ESP_IMAGE_HEADER_MAGIC) {
        // The merged image starts with blank flash before the bootloader.
        if (b[0] == 0xff && total > 0x10000)
            return "That is the merged image (for USB flashing). Use " FW_FILE ".";
        return "That is not an ESP32 firmware file. Use " FW_FILE ".";
    }
    if (h->chip_id != ESP_CHIP_ID_ESP32C5) return "That firmware is for a different chip. Use " FW_FILE ".";
    const esp_app_desc_t *d = (const esp_app_desc_t *)(b + sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t));
    if (d->magic_word != ESP_APP_DESC_MAGIC_WORD)
        return "That is not an application image (a bootloader?). Use " FW_FILE ".";
    if (strncmp(d->project_name, esp_app_get_description()->project_name, sizeof d->project_name) != 0)
        return "That firmware is for a different device. Use " FW_FILE ".";
    return NULL;
}

static esp_err_t h_update(httpd_req_t *req)
{
    const size_t total = req->content_len;
    if (s_busy) {
        drain(req, total);
        return reply(req, "409 Conflict", "An upload is already running.");
    }
    s_busy = true;
    touch();
    s_state = ST_RECEIVING;
    s_progress = 0;
    const esp_partition_t *part = esp_ota_get_next_update_partition(NULL);
    if (!part) {
        drain(req, total);
        return fail(req, "500 Internal Server Error",
                    "This receiver has no update slot. Flash RX58_ESP32C5-merged.bin over USB once.");
    }
    if (total == 0) return fail(req, "411 Length Required", "Empty upload.");
    if (total > part->size) {
        drain(req, total);
        return fail(req, "413 Payload Too Large", "That file is too big to be the firmware. Use " FW_FILE ".");
    }

    // The image header and app description, before touching flash.
    size_t got = 0;
    while (got < HEAD_BYTES && got < total) {
        const int n = recv_some(req, s_buf + got, (total < sizeof s_buf ? total : sizeof s_buf) - got);
        if (n <= 0) return fail(req, "408 Request Timeout", "Upload failed: the connection dropped. Try again.");
        got += (size_t)n;
    }
    const char *why = updater_check_image(s_buf, got, total);
    if (why) {
        drain(req, total - got);
        return fail(req, "400 Bad Request", why);
    }
    char new_version[sizeof(((esp_app_desc_t *)0)->version)];
    strlcpy(new_version, ((const esp_app_desc_t *)(s_buf + sizeof(esp_image_header_t) +
                                                   sizeof(esp_image_segment_header_t)))->version,
            sizeof new_version);
    printf("OK update: receiving %u bytes, version %s, into %s\n", (unsigned)total, new_version, part->label);

    // A fresh image still on probation (rollback) can't start an update.
    updater_mark_valid();
    esp_ota_handle_t ota;
    esp_err_t err = esp_ota_begin(part, OTA_WITH_SEQUENTIAL_WRITES, &ota);
    if (err != ESP_OK) {
        drain(req, total - got);
        return fail(req, "500 Internal Server Error", "Could not start writing the update.");
    }
    size_t done = got;
    err = esp_ota_write(ota, s_buf, got);
    while (err == ESP_OK && done < total) {
        const size_t want = total - done < sizeof s_buf ? total - done : sizeof s_buf;
        const int n = recv_some(req, s_buf, want);
        if (n <= 0) {
            esp_ota_abort(ota);
            return fail(req, "408 Request Timeout", "Upload failed: the connection dropped. Try again.");
        }
        err = esp_ota_write(ota, s_buf, (size_t)n);
        done += (size_t)n;
        s_progress = (uint16_t)(done * 1000u / total);
        touch();
    }
    if (err != ESP_OK) {
        esp_ota_abort(ota);
        drain(req, total - done);
        return fail(req, "500 Internal Server Error", "Writing the update to flash failed.");
    }
    s_state = ST_VERIFYING;
    err = esp_ota_end(ota);
    if (err == ESP_ERR_OTA_VALIDATE_FAILED)
        return fail(req, "400 Bad Request", "The file is damaged (checksum). Download it again.");
    if (err == ESP_OK) err = esp_ota_set_boot_partition(part);
    if (err != ESP_OK) return fail(req, "500 Internal Server Error", "Saving the update failed.");

    s_progress = 1000;
    s_state = ST_DONE;
    printf("OK update: done, restarting into version %s\n", new_version);
    char msg[160];
    snprintf(msg, sizeof msg, "Updated to version %s. The receiver restarts now; you can disconnect.", new_version);
    reply(req, "200 OK", msg);
    s_restart_at_us = esp_timer_get_time() + 1500000;
    return ESP_OK;
}

static esp_err_t h_cancel(httpd_req_t *req)
{
    if (s_busy) return reply(req, "409 Conflict", "An upload is running.");
    printf("OK update mode: cancelled from the page\n");
    s_restart_at_us = esp_timer_get_time() + 500000;
    return reply(req, "200 OK", "Leaving update mode.");
}

static esp_err_t http_start(void)
{
    httpd_config_t c = HTTPD_DEFAULT_CONFIG();
    c.stack_size = 6144;
    c.max_open_sockets = 4;
    c.lru_purge_enable = true;
    c.recv_wait_timeout = 10;
    c.send_wait_timeout = 10;
    c.uri_match_fn = httpd_uri_match_wildcard;
    httpd_handle_t srv = NULL;
    esp_err_t err = httpd_start(&srv, &c);
    if (err != ESP_OK) return err;
    const httpd_uri_t uris[] = {
        {.uri = "/", .method = HTTP_GET, .handler = h_page},
        {.uri = "/update", .method = HTTP_POST, .handler = h_update},
        {.uri = "/cancel", .method = HTTP_POST, .handler = h_cancel},
        {.uri = "/*", .method = HTTP_GET, .handler = h_redirect},     // last: catches the rest
    };
    for (size_t i = 0; i < sizeof uris / sizeof uris[0]; ++i)
        if ((err = httpd_register_uri_handler(srv, &uris[i])) != ESP_OK) return err;
    return ESP_OK;
}

// -------------------------------------------------------------- main loop

static void leave(const char *why) __attribute__((noreturn));
static void leave(const char *why)
{
    printf("OK update mode: %s, restarting into the receiver\n", why);
    fflush(stdout);
    vTaskDelay(pdMS_TO_TICKS(20));
    esp_restart();
}

void updater_main(void)
{
    touch();
    bus_set_block_builder(build_block, 0);
    if (rssi_out_init() == ESP_OK) rssi_out_set(0);    // the RX5808 no-signal level
    printf("OK update mode (firmware %s)\n", esp_app_get_description()->version);

    char ssid[16];
    esp_err_t err = wifi_ap_start(ssid, sizeof ssid);
    if (err == ESP_OK) err = http_start();
    if (err == ESP_OK) xTaskCreate(dns_task, "dns", 3072, NULL, 4, NULL);
    // As in the receiver: the bus's input filters once Wi-Fi has started.
    printf("OK bus filters %u\n", bus_filters(7u));
    if (err == ESP_OK) {
        printf("OK update: join Wi-Fi %s (password %s), open http://192.168.4.1\n", ssid, UPDATER_PASSWORD);
    } else {
        printf("ERR update: Wi-Fi/web start failed: %s\n", esp_err_to_name(err));
        s_state = ST_ERROR;
    }
    const int64_t t_err = esp_timer_get_time();

    for (;;) {
        // Console once per ms (CLAUDE.md): B = ROM loader, C = leave.
        uint8_t buf[16];
        const int n = usb_serial_jtag_read_bytes(buf, sizeof buf, 0);
        for (int i = 0; i < n; ++i) {
            if (buf[i] == DLBOOT_KEY) {
                (void)esp_wifi_stop();
                dlboot_reboot();
            }
            if (buf[i] == 'C' && !s_busy) leave("cancelled from the console");
        }
        if (regs_take_update_request() == UPDATE_LEAVE && !s_busy) leave("cancelled by the host");
        const int64_t now = esp_timer_get_time();
        if (s_restart_at_us && now >= s_restart_at_us) leave(s_state == ST_DONE ? "update done" : "cancelled");
        if (!s_busy && now - s_last_activity_us > (int64_t)UPDATER_TIMEOUT_S * 1000000)
            leave("no upload for 10 minutes");
        if (err != ESP_OK && now - t_err > 5000000) leave("Wi-Fi failed");
        vTaskDelay(1);
    }
}

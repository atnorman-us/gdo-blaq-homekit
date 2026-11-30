#include "diag_webserver.h"
#include "log_ring_buffer.h"
#include "activity_history.h"
#include "cJSON.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <strings.h>

#include "esp_app_desc.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "mdns.h"
#include "nvs.h"
#include "esp_random.h"
#include "mbedtls/pkcs5.h"
#include "mbedtls/md.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"

#include "gdo.h"
#include "gdo_settings.h"
#include "homekit_decl.h"
#include "homekit_notify.h"
#include "close_schedule.h"
#include "request_origin.h"
#include "clock_sync.h"
#include "diagnostics_counters.h"

// Small read-only accessors defined alongside the state they own, so this
// file doesn't need its own copies of "last known" state. See
// gdo-blaq-homekit.cpp and homekit.cpp for the implementations.
extern "C" void gdo_diag_get_last_states(gdo_door_state_t *door,
                                          gdo_light_state_t *light,
                                          gdo_lock_state_t *lock,
                                          gdo_obstruction_state_t *obstruction,
                                          gdo_motion_state_t *motion);
extern "C" bool gdo_diag_get_pairing_fault(void);
extern "C" int homekit_get_connected_session_count(void);

// Auto-close accessors now come from gdo_settings.h above, instead of a
// second hand-maintained copy of the same declarations here - see that
// header for why.

static const char *TAG = "DIAGWEB";
#define DIAG_WEB_PORT 8080
#define LOG_BUFFER_CAPACITY (64 * 1024)
#define DIAG_MDNS_HOSTNAME_PREFIX "gdo-blaq"
#define DEVICE_NAME_MAX_LEN 32
#define DEVICE_NAME_NVS_KEY "dev_name"

static char s_device_id[7] = "000000";
static char s_mdns_host[32] = DIAG_MDNS_HOSTNAME_PREFIX;
static char s_device_name[DEVICE_NAME_MAX_LEN + 1] = "";
static bool s_mdns_started = false;

// Trims leading/trailing ASCII whitespace and validates a user-chosen device
// label. Empty string is accepted (clears the custom label back to the
// MAC-derived default). Non-empty labels must be 1..DEVICE_NAME_MAX_LEN
// printable ASCII characters (0x20..0x7e).
static bool validate_device_name(const char *raw, char *out, size_t out_size)
{
    if (!raw || !out || out_size == 0) return false;
    while (*raw == ' ' || *raw == '\t' || *raw == '\r' || *raw == '\n') {
        ++raw;
    }
    size_t len = strlen(raw);
    while (len > 0 && (raw[len - 1] == ' ' || raw[len - 1] == '\t' ||
                       raw[len - 1] == '\r' || raw[len - 1] == '\n')) {
        --len;
    }
    if (len == 0) {
        out[0] = '\0';
        return true;
    }
    if (len > DEVICE_NAME_MAX_LEN || len >= out_size) {
        return false;
    }
    for (size_t i = 0; i < len; ++i) {
        unsigned char c = (unsigned char)raw[i];
        if (c < 0x20 || c > 0x7e) {
            return false;
        }
    }
    memcpy(out, raw, len);
    out[len] = '\0';
    return true;
}

static void format_display_name(char *out, size_t out_size)
{
    if (!out || out_size == 0) return;
    if (s_device_name[0] != '\0') {
        snprintf(out, out_size, "%s", s_device_name);
    } else {
        snprintf(out, out_size, "Garage Door %s", s_device_id);
    }
}

static void init_device_identity(void)
{
    uint8_t mac[8] = {0};
    if (esp_efuse_mac_get_default(mac) == ESP_OK) {
        snprintf(s_device_id, sizeof(s_device_id), "%02X%02X%02X", mac[3], mac[4], mac[5]);
        snprintf(s_mdns_host, sizeof(s_mdns_host), "%s-%02x%02x%02x",
                 DIAG_MDNS_HOSTNAME_PREFIX, mac[3], mac[4], mac[5]);
    }
    nvs_handle_t handle;
    if (nvs_open("gdo_admin", NVS_READONLY, &handle) == ESP_OK) {
        char stored_name[DEVICE_NAME_MAX_LEN + 1] = {0};
        size_t name_len = sizeof(stored_name);
        if (nvs_get_str(handle, DEVICE_NAME_NVS_KEY, stored_name, &name_len) == ESP_OK &&
            validate_device_name(stored_name, s_device_name, sizeof(s_device_name))) {
            // Loaded valid custom label.
        } else {
            s_device_name[0] = '\0';
        }
        nvs_close(handle);
    }
}

// Safely copies at most max_src bytes (stopping at NUL) from src into dst,
// escaping characters that would break a JSON string literal.
static void json_escape_copy(const char *src, size_t max_src, char *dst, size_t dst_size)
{
    if (!dst || dst_size == 0) return;
    if (!src) {
        dst[0] = '\0';
        return;
    }
    size_t o = 0;
    for (size_t i = 0; i < max_src && src[i] != '\0'; ++i) {
        unsigned char c = (unsigned char)src[i];
        const char *esc = nullptr;
        char ubuf[8];
        switch (c) {
            case '"':  esc = "\\\""; break;
            case '\\': esc = "\\\\"; break;
            case '\b': esc = "\\b";  break;
            case '\f': esc = "\\f";  break;
            case '\n': esc = "\\n";  break;
            case '\r': esc = "\\r";  break;
            case '\t': esc = "\\t";  break;
            default:
                if (c < 0x20) {
                    snprintf(ubuf, sizeof(ubuf), "\\u%04x", c);
                    esc = ubuf;
                }
                break;
        }
        if (esc) {
            size_t elen = strlen(esc);
            if (o + elen >= dst_size) break;
            memcpy(dst + o, esc, elen);
            o += elen;
        } else {
            if (o + 1 >= dst_size) break;
            dst[o++] = (char)c;
        }
    }
    dst[o] = '\0';
}

// Persistent so diag_webserver_restart() can stop and recreate it after a
// WiFi bounce - the underlying httpd socket doesn't reliably survive an
// interface going down and coming back up.
static httpd_handle_t s_server = nullptr;
// True once the server has started successfully, so a restart that fails
// (sockets exhausted, heap pressure) is retried on the next network event
// instead of being skipped forever because s_server is null.
static bool s_server_started_once = false;

// Reused across every /logs and /logs/download request instead of
// malloc()/free() per request. The dashboard auto-refreshes /logs every 3s
// while open - repeatedly allocating and freeing a 64KB block that often
// can fragment the heap over a long uptime, occasionally failing an
// allocation and surfacing as a spurious 500 error. Allocating once at
// startup avoids that entirely.
static char *s_log_scratch = nullptr;
static SemaphoreHandle_t s_log_scratch_mutex = nullptr;

static void ensure_log_scratch_buffer(size_t capacity)
{
    if (!s_log_scratch) {
        s_log_scratch = (char *)malloc(capacity);
        if (!s_log_scratch) {
            ESP_LOGE(TAG, "Failed to allocate %u byte log scratch buffer", (unsigned)capacity);
        }
    }
    if (!s_log_scratch_mutex) {
        s_log_scratch_mutex = xSemaphoreCreateMutex();
    }
}

static const char *reset_reason_to_string(esp_reset_reason_t reason)
{
    switch (reason) {
        case ESP_RST_POWERON:   return "Power-on";
        case ESP_RST_EXT:       return "External pin";
        case ESP_RST_SW:        return "Software (esp_restart)";
        case ESP_RST_PANIC:     return "Panic/exception";
        case ESP_RST_INT_WDT:   return "Interrupt watchdog";
        case ESP_RST_TASK_WDT:  return "Task watchdog";
        case ESP_RST_WDT:       return "Other watchdog";
        case ESP_RST_DEEPSLEEP: return "Deep sleep wake";
        case ESP_RST_BROWNOUT:  return "Brownout";
        case ESP_RST_SDIO:      return "SDIO";
        default:                return "Unknown";
    }
}

// A user-chosen admin password, set once via the diagnostics page on first
// use (see admin_set_password_post_handler()) and required for every
// mutating action from then on, including firmware install. Stored as a
// salted SHA-256 hash, never the password itself - a copy of NVS/flash
// contents shouldn't hand over a password the user may have reused
// elsewhere. Signature verification is a separate requirement from this
// password entirely; this firmware doesn't do that - see the "signed
// firmware" discussion in git history for that tradeoff.
static uint8_t s_admin_pw_salt[16];
static uint8_t s_admin_pw_hash[32];
static uint32_t s_admin_pw_iterations;
static bool s_admin_password_set = false;

#define ADMIN_PASSWORD_MIN_LEN 8
#define ADMIN_PASSWORD_MAX_LEN 64

// Iteration count used for every NEWLY set password - stored alongside the
// salt/hash (not assumed at verify time) so it can be raised in a future
// firmware update without invalidating passwords set under the old count.
// Deliberately modest compared to a typical web service's login-only
// PBKDF2 (which might reasonably use 100k+ iterations, ~100-250ms): this
// check runs on every mutating request to this device, not once at login
// (there's no session concept here) - including the dashboard's periodic
// log auto-refresh. A cost that's fine to pay once per login becomes a
// continuous tax on a real-time-ish embedded controller if paid every few
// seconds. 4096 - the same iteration count WPA2's PSK derivation uses, for
// comparison, a working precedent on similar-class embedded WiFi hardware
// - meaningfully raises the cost of brute-forcing a stolen NVS/flash dump
// over a single SHA-256 round, without adding perceptible per-request
// latency given this chip's hardware SHA acceleration
// (CONFIG_MBEDTLS_HARDWARE_SHA).
#define ADMIN_PASSWORD_PBKDF2_ITERATIONS 4096

// Returns false if the KDF failed (e.g. SHA-256 unavailable, out of memory),
// in which case out_hash is unspecified and must not be stored or compared.
static bool hash_admin_password(const char *password, size_t len, const uint8_t *salt,
                                 uint32_t iterations, uint8_t *out_hash)
{
    int rc = mbedtls_pkcs5_pbkdf2_hmac_ext(MBEDTLS_MD_SHA256,
                                            (const unsigned char *)password, len,
                                            salt, sizeof(s_admin_pw_salt),
                                            iterations, sizeof(s_admin_pw_hash), out_hash);
    if (rc != 0) {
        ESP_LOGE(TAG, "PBKDF2 failed: -0x%04x", (unsigned)-rc);
        return false;
    }
    return true;
}

// Reads one request header into buf. Returns 0 when absent, 1 when read, and
// -1 when present but too long or unreadable - callers must treat -1 as a
// failure, not as "absent", or an oversized header slips past the checks.
static int copy_req_header(httpd_req_t *req, const char *name, char *buf, size_t size)
{
    buf[0] = '\0';
    size_t len = httpd_req_get_hdr_value_len(req, name);
    if (len == 0) return 0;
    if (len >= size) return -1;
    if (httpd_req_get_hdr_value_str(req, name, buf, size) != ESP_OK) {
        buf[0] = '\0';
        return -1;
    }
    return 1;
}

// See request_origin.h. Applied to the one endpoint that has no password
// check; the answer is a 403 so the page's own error path reports it.
static bool reject_unless_own_page(httpd_req_t *req)
{
    char host[128], origin[160], site[32];
    bool bad_header = copy_req_header(req, "Host", host, sizeof(host)) < 0;
    bad_header |= copy_req_header(req, "Origin", origin, sizeof(origin)) < 0;
    bad_header |= copy_req_header(req, "Sec-Fetch-Site", site, sizeof(site)) < 0;
    if (!bad_header && request_from_own_page(host, origin, site)) return true;
    ESP_LOGW(TAG, "Refusing cross-origin request (Host=%s Origin=%s Sec-Fetch-Site=%s%s)",
             host, origin, site, bad_header ? ", oversized header" : "");
    httpd_resp_send_err(req, HTTPD_403_FORBIDDEN,
                        "Cross-origin request refused - open the diagnostics page by the device's IP address or its gdo-blaq-xxxxxx.local name");
    return false;
}

// Loads a previously-set password's salt+hash+iteration count, if any.
// Returns false only on genuine NVS access failure (used to retry boot,
// same as before) - "no password set yet" is a normal, expected state on a
// fresh device, not a failure, and simply leaves s_admin_password_set false.
struct admin_credentials_t {
    uint32_t iterations;
    uint8_t salt[16];
    uint8_t hash[32];
};

static bool authorize_mutation(httpd_req_t *req)
{
    if (!s_admin_password_set) {
        httpd_resp_send_err(req, HTTPD_403_FORBIDDEN, "No admin password set - open the diagnostics page to set one first");
        return false;
    }
    char supplied[ADMIN_PASSWORD_MAX_LEN + 1] = {};
    size_t len = httpd_req_get_hdr_value_len(req, "X-GDO-Token");
    if (len == 0 || len > ADMIN_PASSWORD_MAX_LEN ||
        httpd_req_get_hdr_value_str(req, "X-GDO-Token", supplied, sizeof(supplied)) != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_401_UNAUTHORIZED, "Admin password required");
        return false;
    }
    uint8_t candidate[sizeof(s_admin_pw_hash)];
    bool hashed = hash_admin_password(supplied, strlen(supplied), s_admin_pw_salt, s_admin_pw_iterations, candidate);
    for (volatile char *p = supplied; p < supplied + sizeof(supplied); ++p) *p = 0;
    if (!hashed) {
        // Fail closed: an uninitialised candidate must never be compared.
        httpd_resp_send_err(req, HTTPD_401_UNAUTHORIZED, "Admin password could not be verified");
        return false;
    }
    unsigned difference = 0;
    for (size_t i = 0; i < sizeof(candidate); ++i) difference |= candidate[i] ^ s_admin_pw_hash[i];
    if (difference) {
        httpd_resp_send_err(req, HTTPD_401_UNAUTHORIZED, "Invalid admin password");
        return false;
    }
    return true;
}


static bool init_admin_credentials(void)
{
    nvs_handle_t handle;
    if (nvs_open("gdo_admin", NVS_READWRITE, &handle) != ESP_OK) return false;
    admin_credentials_t credentials = {};
    size_t length = sizeof(credentials);
    esp_err_t result = nvs_get_blob(handle, "credentials", &credentials, &length);
    if (result == ESP_OK && length == sizeof(credentials) && credentials.iterations > 0) {
        memcpy(s_admin_pw_salt, credentials.salt, sizeof(credentials.salt));
        memcpy(s_admin_pw_hash, credentials.hash, sizeof(credentials.hash));
        s_admin_pw_iterations = credentials.iterations;
        s_admin_password_set = true;
    } else if (result == ESP_ERR_NVS_NOT_FOUND) {
        size_t salt_len = sizeof(s_admin_pw_salt), hash_len = sizeof(s_admin_pw_hash);
        esp_err_t salt_result = nvs_get_blob(handle, "pw_salt", s_admin_pw_salt, &salt_len);
        esp_err_t hash_result = nvs_get_blob(handle, "pw_hash", s_admin_pw_hash, &hash_len);
        esp_err_t iter_result = nvs_get_u32(handle, "pw_iter", &s_admin_pw_iterations);
        s_admin_password_set = salt_result == ESP_OK && hash_result == ESP_OK && iter_result == ESP_OK &&
            salt_len == sizeof(s_admin_pw_salt) && hash_len == sizeof(s_admin_pw_hash) && s_admin_pw_iterations > 0;
        if (!s_admin_password_set && !(salt_result == ESP_ERR_NVS_NOT_FOUND &&
            hash_result == ESP_ERR_NVS_NOT_FOUND && iter_result == ESP_ERR_NVS_NOT_FOUND)) {
            nvs_close(handle);
            return false; // Partial/corrupt credentials must never reopen enrollment.
        }
    } else {
        nvs_close(handle);
        return false;
    }
    nvs_close(handle);
    return true;
}

// Only usable before any password has ever been set - once one exists, this
// always refuses, same trust basis as every other mutating endpoint here
// (nothing unauthenticated may change what's required to authenticate).
// There's deliberately no "forgot password" recovery beyond erasing NVS
// entirely (which also wipes WiFi/HomeKit/rolling-code state) - the same
// tradeoff most consumer routers and IoT devices make for their admin
// password.
static esp_err_t admin_write_password(httpd_req_t *req, bool changing)
{
    if (changing && !authorize_mutation(req)) return ESP_FAIL;
    if (!changing && s_admin_password_set) {
        httpd_resp_send_err(req, HTTPD_403_FORBIDDEN, "Admin password already set");
        return ESP_FAIL;
    }
    // Before any password exists this is the only unauthenticated write, and
    // a plain POST from any web page on the LAN could otherwise set it.
    if (!changing && !reject_unless_own_page(req)) return ESP_FAIL;
    if (req->content_len < ADMIN_PASSWORD_MIN_LEN || req->content_len > ADMIN_PASSWORD_MAX_LEN) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Password must be 8-64 characters");
        return ESP_FAIL;
    }
    char password[ADMIN_PASSWORD_MAX_LEN + 1] = {};
    int received = 0;
    while (received < req->content_len) {
        int n = httpd_req_recv(req, password + received, req->content_len - received);
        if (n <= 0) {
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Failed to read body");
            return ESP_FAIL;
        }
        received += n;
    }
    password[received] = '\0';

    // Every later request carries this password in the X-GDO-Token header.
    // Browsers strip leading/trailing whitespace from header values and
    // cannot send non-ASCII bytes in one, so a password with either would be
    // stored here and then never match again - a permanent lockout.
    for (int i = 0; i < received; ++i) {
        unsigned char c = (unsigned char)password[i];
        if (c < 0x20 || c > 0x7e) {
            memset(password, 0, sizeof(password));
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                                "Password must use printable ASCII characters only");
            return ESP_FAIL;
        }
    }
    if (password[0] == ' ' || password[received - 1] == ' ') {
        memset(password, 0, sizeof(password));
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                            "Password cannot start or end with a space");
        return ESP_FAIL;
    }

    uint8_t salt[sizeof(s_admin_pw_salt)];
    esp_fill_random(salt, sizeof(salt));
    uint8_t hash[sizeof(s_admin_pw_hash)];
    bool hashed = hash_admin_password(password, (size_t)received, salt,
                                      ADMIN_PASSWORD_PBKDF2_ITERATIONS, hash);
    // Done with the plaintext - don't let it linger in memory any longer than needed.
    memset(password, 0, sizeof(password));
    if (!hashed) {
        // Storing an uninitialised hash would lock the device out for good.
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }

    nvs_handle_t handle;
    esp_err_t err = nvs_open("gdo_admin", NVS_READWRITE, &handle);
    if (err == ESP_OK) {
        admin_credentials_t credentials = {};
        credentials.iterations = ADMIN_PASSWORD_PBKDF2_ITERATIONS;
        memcpy(credentials.salt, salt, sizeof(salt));
        memcpy(credentials.hash, hash, sizeof(hash));
        err = nvs_set_blob(handle, "credentials", &credentials, sizeof(credentials));
        if (err == ESP_OK) err = nvs_commit(handle);
        nvs_close(handle);
    }
    if (err != ESP_OK) {
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }
    memcpy(s_admin_pw_salt, salt, sizeof(salt));
    memcpy(s_admin_pw_hash, hash, sizeof(hash));
    s_admin_pw_iterations = ADMIN_PASSWORD_PBKDF2_ITERATIONS;
    s_admin_password_set = true;
    ESP_LOGI(TAG, "Admin password set via diagnostics page");
    httpd_resp_set_type(req, "text/plain");
    return httpd_resp_send(req, "ok", 2);
}

static esp_err_t admin_set_password_post_handler(httpd_req_t *req)
{
    return admin_write_password(req, false);
}

static esp_err_t admin_change_password_post_handler(httpd_req_t *req)
{
    return admin_write_password(req, true);
}


static void delayed_restart_task(void *arg)
{
    // Give the HTTP response time to actually flush over the socket before
    // rebooting - esp_restart() doesn't wait for pending sends.
    vTaskDelay(pdMS_TO_TICKS(500));
    esp_restart();
}

static esp_err_t restart_post_handler(httpd_req_t *req)
{
    if (!authorize_mutation(req)) return ESP_FAIL;
    ESP_LOGW(TAG, "Restart requested via diagnostics web server");

    httpd_resp_set_type(req, "text/plain");
    httpd_resp_send(req, "Restarting...", HTTPD_RESP_USE_STRLEN);

    xTaskCreate(delayed_restart_task, "diag_restart", 2048, NULL,
                tskIDLE_PRIORITY + 1, NULL);
    return ESP_OK;
}

// Only one upload can be in flight at a time - guards against a second
// concurrent POST racing the same esp_ota_handle_t. The httpd task processes
// requests one at a time by default (no worker pool is configured here), so
// this is belt-and-suspenders rather than a load-bearing lock.
static bool s_ota_upload_in_progress = false;

#define OTA_UPLOAD_CHUNK_SIZE 4096

// Two-step upload: /firmware/update validates and writes the image but
// stops short of committing it as the boot target, so the browser can show
// the detected version and let the user confirm before the device reboots
// into it. The image sits harmlessly on flash either way - a second upload
// (or a fresh confirm/cancel cycle) just overwrites the same inactive
// partition, so there's nothing to explicitly "undo" on cancel/expiry.
static const esp_partition_t *s_ota_pending_partition = nullptr;
// The slot most recently written by an upload that has not been confirmed.
// esp_ota_begin() erased the firmware that was there, so "roll back to the
// other slot" would boot the cancelled upload, not the previous release.
// Eligibility survives cancel, expiry, failed uploads, and reboot.
// Persist ineligibility BEFORE erasing an image. Unknown slots are ineligible:
// older firmware may read stale legacy credentials/settings after blob migration.
// Only a healthy boot of format-compatible firmware records explicit eligibility.
static bool ota_slot_eligible(const esp_partition_t *partition)
{
    nvs_handle_t handle;
    if (nvs_open("gdo_ota", NVS_READWRITE, &handle) != ESP_OK) return false;
    uint8_t blocked = 0;
    esp_err_t err = nvs_get_u8(handle, partition->label, &blocked);
    nvs_close(handle);
    return err == ESP_OK && blocked == 0;
}

static bool ota_block_slot(const esp_partition_t *partition, bool blocked)
{
    nvs_handle_t handle;
    if (nvs_open("gdo_ota", NVS_READWRITE, &handle) != ESP_OK) return false;
    esp_err_t err = nvs_set_u8(handle, partition->label, blocked ? 1 : 0);
    if (err == ESP_OK) err = nvs_commit(handle);
    nvs_close(handle);
    return err == ESP_OK;
}
static int64_t s_ota_pending_since_ms = 0;
static char s_ota_pending_version[32] = {0};
#define OTA_CONFIRM_EXPIRY_MS (10 * 60 * 1000)

static void ota_clear_pending(void)
{
    s_ota_pending_partition = nullptr;
    s_ota_pending_since_ms = 0;
    s_ota_pending_version[0] = '\0';
}

// Application descriptors are upload-controlled strings. Escape them before
// interpolation into JSON; buffers allow six output bytes per input byte.
static void escape_json_version(const char *input, char *output, size_t capacity)
{
    size_t used = 0;
    for (size_t i = 0; i < 32 && input[i] && used + 7 < capacity; ++i) {
        unsigned char c = (unsigned char)input[i];
        if (c == '"' || c == '\\') { output[used++] = '\\'; output[used++] = c; }
        else if (c < 0x20 || c >= 0x7f) { used += snprintf(output + used, capacity - used, "\\u%04x", c); }
        else output[used++] = c;
    }
    output[used] = '\0';
}

static esp_err_t firmware_receive(httpd_req_t *req, int image_size)
{
    if (image_size <= 0) {
        httpd_resp_send_err(req, HTTPD_411_LENGTH_REQUIRED, "Content-Length required");
        return ESP_FAIL;
    }

    if (s_ota_upload_in_progress) {
        httpd_resp_set_status(req, "409 Conflict");
        httpd_resp_set_type(req, "text/plain");
        httpd_resp_send(req, "An upload is already in progress", HTTPD_RESP_USE_STRLEN);
        return ESP_FAIL;
    }

    const esp_partition_t *target = esp_ota_get_next_update_partition(NULL);
    if (!target) {
        ESP_LOGE(TAG, "No OTA update partition available");
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }

    if ((size_t)image_size > target->size) {
        ESP_LOGW(TAG, "Firmware upload (%d bytes) too large for OTA partition (%u bytes)",
                 image_size, (unsigned)target->size);
        httpd_resp_send_err(req, HTTPD_413_CONTENT_TOO_LARGE, "Image larger than OTA partition");
        return ESP_FAIL;
    }

    char *chunk = (char *)malloc(OTA_UPLOAD_CHUNK_SIZE);
    if (!chunk) {
        ESP_LOGE(TAG, "Failed to allocate %u byte OTA upload chunk buffer", OTA_UPLOAD_CHUNK_SIZE);
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }

    if (!ota_block_slot(target, true)) {
        free(chunk);
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }
    s_ota_upload_in_progress = true;
    ota_clear_pending();

    esp_ota_handle_t ota_handle = 0;
    esp_err_t err = esp_ota_begin(target, image_size, &ota_handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_begin() failed: %s", esp_err_to_name(err));
        free(chunk);
        s_ota_upload_in_progress = false;
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "Firmware upload starting: %d bytes -> partition '%s'",
             image_size, target->label);

    int remaining = image_size;
    bool ok = true;
    while (remaining > 0) {
        int to_read = remaining < OTA_UPLOAD_CHUNK_SIZE ? remaining : OTA_UPLOAD_CHUNK_SIZE;
        int received = httpd_req_recv(req, chunk, to_read);
        if (received <= 0) {
            ESP_LOGE(TAG, "Firmware upload: recv failed/closed early (%d bytes remaining)", remaining);
            ok = false;
            break;
        }

        err = esp_ota_write(ota_handle, chunk, received);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "esp_ota_write() failed: %s", esp_err_to_name(err));
            ok = false;
            break;
        }

        remaining -= received;
    }

    free(chunk);

    if (!ok) {
        esp_ota_abort(ota_handle);
        s_ota_upload_in_progress = false;
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Upload failed");
        return ESP_FAIL;
    }

    err = esp_ota_end(ota_handle);
    s_ota_upload_in_progress = false;
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_end() failed (invalid image?): %s", esp_err_to_name(err));
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid firmware image");
        return ESP_FAIL;
    }

    esp_app_desc_t app_desc = {};
    esp_err_t desc_err = esp_ota_get_partition_description(target, &app_desc);
    const char *version = (desc_err == ESP_OK) ? app_desc.version : "unknown";

    s_ota_pending_partition = target;

    s_ota_pending_since_ms = esp_timer_get_time() / 1000;
    snprintf(s_ota_pending_version, sizeof(s_ota_pending_version), "%s", version);

    ESP_LOGI(TAG, "Firmware validated: version '%s' written to partition '%s', awaiting confirm",
             version, target->label);

    char escaped_version[200];
    escape_json_version(version, escaped_version, sizeof(escaped_version));
    char resp[280];
    int n = snprintf(resp, sizeof(resp), "{\"partition\":\"%s\",\"version\":\"%s\",\"size\":%d}",
                      target->label, escaped_version, image_size);

    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, resp, (n > 0 && (size_t)n < sizeof(resp)) ? n : HTTPD_RESP_USE_STRLEN);
}

static esp_err_t firmware_update_post_handler(httpd_req_t *req)
{
    if (!authorize_mutation(req)) return ESP_FAIL;
    return firmware_receive(req, req->content_len);
}

static esp_err_t firmware_confirm_post_handler(httpd_req_t *req)
{
    if (!authorize_mutation(req)) return ESP_FAIL;
    if (!s_ota_pending_partition) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "No pending upload to confirm");
        return ESP_FAIL;
    }

    int64_t age_ms = (esp_timer_get_time() / 1000) - s_ota_pending_since_ms;
    if (age_ms > OTA_CONFIRM_EXPIRY_MS) {
        ESP_LOGW(TAG, "Pending firmware confirm expired (%lld ms old) - re-upload required",
                 (long long)age_ms);
        ota_clear_pending();
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Pending upload expired - upload again");
        return ESP_FAIL;
    }

    const esp_partition_t *target = s_ota_pending_partition;
    esp_err_t err = esp_ota_set_boot_partition(target);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_set_boot_partition() failed: %s", esp_err_to_name(err));
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }

    ota_clear_pending();
    activity_record("firmware", "Upload confirmed; restarting");
    ESP_LOGW(TAG, "Firmware confirmed, booting '%s' next - restarting", target->label);

    httpd_resp_set_type(req, "text/plain");
    httpd_resp_send(req, "OK, restarting...", HTTPD_RESP_USE_STRLEN);

    xTaskCreate(delayed_restart_task, "diag_restart", 2048, NULL,
                tskIDLE_PRIORITY + 1, NULL);
    return ESP_OK;
}

static esp_err_t firmware_cancel_post_handler(httpd_req_t *req)
{
    if (!authorize_mutation(req)) return ESP_FAIL;
    // Best-effort: the uploaded image is left in place on flash (it'll just
    // get overwritten by the next upload) - this only clears the
    // server-side "waiting to be confirmed" state so a stray/late confirm
    // can't accidentally commit an upload the user backed out of.
    ota_clear_pending();
    httpd_resp_set_type(req, "text/plain");
    return httpd_resp_send(req, "OK", HTTPD_RESP_USE_STRLEN);
}

static esp_err_t firmware_rollback_post_handler(httpd_req_t *req)
{
    if (!authorize_mutation(req)) return ESP_FAIL;
    if (s_ota_upload_in_progress) {
        httpd_resp_set_status(req, "409 Conflict");
        httpd_resp_set_type(req, "text/plain");
        httpd_resp_send(req, "An upload is in progress", HTTPD_RESP_USE_STRLEN);
        return ESP_FAIL;
    }

    const esp_partition_t *other = esp_ota_get_next_update_partition(NULL);
    esp_app_desc_t app_desc = {};
    if (!other || esp_ota_get_partition_description(other, &app_desc) != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                             "Other OTA slot has no valid image to roll back to");
        return ESP_FAIL;
    }
    if (!ota_slot_eligible(other)) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                             "The other slot is unconfirmed or has unknown settings compatibility. Upload compatible firmware and choose Confirm instead.");
        return ESP_FAIL;
    }

    esp_err_t err = esp_ota_set_boot_partition(other);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_set_boot_partition() failed during rollback: %s", esp_err_to_name(err));
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }

    ESP_LOGW(TAG, "Manual rollback requested, booting '%s' (version '%s') next - restarting",
             other->label, app_desc.version);

    httpd_resp_set_type(req, "text/plain");
    httpd_resp_send(req, "OK, restarting...", HTTPD_RESP_USE_STRLEN);

    xTaskCreate(delayed_restart_task, "diag_restart", 2048, NULL,
                tskIDLE_PRIORITY + 1, NULL);
    return ESP_OK;
}

// Body: application/x-www-form-urlencoded, e.g. "enabled=1&minutes=45".
// Neither value can contain characters needing percent-decoding (a
// checkbox and a plain integer), so a simple substring/strtoul parse is
// enough - no need to pull in a URL-decoding helper for this.
static esp_err_t auto_close_settings_post_handler(httpd_req_t *req)
{
    if (!authorize_mutation(req)) return ESP_FAIL;
    char buf[64] = {0};
    int len = req->content_len;
    if (len <= 0 || len >= (int)sizeof(buf)) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Bad request body");
        return ESP_FAIL;
    }

    int received = 0;
    while (received < len) {
        int n = httpd_req_recv(req, buf + received, len - received);
        if (n <= 0) {
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Failed to read body");
            return ESP_FAIL;
        }
        received += n;
    }
    buf[received] = '\0';

    char flag[4] = {0};
    bool enabled = form_get_param(buf, "enabled", flag, sizeof(flag)) &&
                   flag[0] == '1' && flag[1] == '\0';

    char min_str[16] = {0};
    if (!form_get_param(buf, "minutes", min_str, sizeof(min_str)) || min_str[0] == '\0') {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Minutes must be between 1 and 1440");
        return ESP_FAIL;
    }
    for (size_t i = 0; min_str[i] != '\0'; ++i) {
        if (min_str[i] < '0' || min_str[i] > '9') {
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Minutes must be between 1 and 1440");
            return ESP_FAIL;
        }
    }
    unsigned long parsed = strtoul(min_str, nullptr, 10);
    if (parsed == 0 || parsed > 1440) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Minutes must be between 1 and 1440");
        return ESP_FAIL;
    }
    uint32_t minutes = (uint32_t)parsed;

    if (gdo_set_auto_close_timeout_ms(minutes * 60000u) != ESP_OK ||
        gdo_set_auto_close_enabled(enabled) != ESP_OK) {
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "Auto-close settings updated via web: enabled=%s, minutes=%u",
             enabled ? "true" : "false", (unsigned)minutes);

    httpd_resp_set_type(req, "text/plain");
    return httpd_resp_send(req, "OK", HTTPD_RESP_USE_STRLEN);
}

// Body: "enabled=1" or "enabled=0". Mutes/unmutes the buzzer of the 5 s
// warning that precedes every firmware-initiated close; the LED flash and
// the warning period itself are unaffected.
static esp_err_t pre_close_buzzer_post_handler(httpd_req_t *req)
{
    if (!authorize_mutation(req)) return ESP_FAIL;
    char buf[32] = {};
    int len = req->content_len;
    if (len <= 0 || len >= (int)sizeof(buf)) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Bad body length");
        return ESP_FAIL;
    }
    int received = 0;
    while (received < len) {
        int n = httpd_req_recv(req, buf + received, len - received);
        if (n <= 0) {
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Failed to read body");
            return ESP_FAIL;
        }
        received += n;
    }
    buf[received] = '\0';
    char flag[4] = {0};
    if (!form_get_param(buf, "enabled", flag, sizeof(flag)) ||
        ((flag[0] != '0' && flag[0] != '1') || flag[1] != '\0')) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Bad request body");
        return ESP_FAIL;
    }
    bool enabled = (flag[0] == '1');
    if (gdo_set_pre_close_buzzer(enabled) != ESP_OK) {
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }
    ESP_LOGI(TAG, "Pre-close buzzer %s via web", enabled ? "enabled" : "muted");
    httpd_resp_set_type(req, "text/plain");
    return httpd_resp_send(req, "OK", HTTPD_RESP_USE_STRLEN);
}

// Body: application/x-www-form-urlencoded, e.g.
// "enabled=1&time=23%3A00&tz=PST8PDT%2CM3.2.0%2CM11.1.0". The timezone can
// contain characters the browser percent-encodes, so this one does use the
// decoding parser in form_parse.h (unlike the auto-close handler above).
static esp_err_t close_schedule_post_handler(httpd_req_t *req)
{
    if (!authorize_mutation(req)) return ESP_FAIL;
    char buf[256] = {0};
    int len = req->content_len;
    if (len <= 0 || len >= (int)sizeof(buf)) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Bad request body");
        return ESP_FAIL;
    }

    int received = 0;
    while (received < len) {
        int n = httpd_req_recv(req, buf + received, len - received);
        if (n <= 0) {
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Failed to read body");
            return ESP_FAIL;
        }
        received += n;
    }
    buf[received] = '\0';

    gdo_close_schedule_t sched;
    switch (close_schedule_parse_form(buf, &sched)) {
    case CLOSE_SCHEDULE_FORM_OK:
        break;
    case CLOSE_SCHEDULE_FORM_BAD_TIME:
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Time must be HH:MM (00:00-23:59)");
        return ESP_FAIL;
    default:
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                            "Timezone must be a POSIX TZ string with a UTC offset, e.g. EST5EDT,M3.2.0,M11.1.0 (not a name like EST or America/New_York)");
        return ESP_FAIL;
    }

    if (gdo_set_close_schedule(&sched) != ESP_OK) {
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "Close schedule updated via web: enabled=%s, %02u:%02u, tz=%s",
             sched.enabled ? "true" : "false",
             (unsigned)(sched.minute / 60), (unsigned)(sched.minute % 60), sched.tz);

    httpd_resp_set_type(req, "text/plain");
    return httpd_resp_send(req, "OK", HTTPD_RESP_USE_STRLEN);
}

// Body: application/x-www-form-urlencoded, e.g. "name=Single%20Garage%20Door".
// Empty value clears the custom label back to the MAC-derived default.
static esp_err_t device_name_post_handler(httpd_req_t *req)
{
    if (!authorize_mutation(req)) return ESP_FAIL;
    char buf[192] = {0};
    int len = req->content_len;
    if (len <= 0 || len >= (int)sizeof(buf)) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Bad request body");
        return ESP_FAIL;
    }

    int received = 0;
    while (received < len) {
        int n = httpd_req_recv(req, buf + received, len - received);
        if (n <= 0) {
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Failed to read body");
            return ESP_FAIL;
        }
        received += n;
    }
    buf[received] = '\0';

    char raw_name[DEVICE_NAME_MAX_LEN * 2 + 1] = {0};
    if (!form_get_param(buf, "name", raw_name, sizeof(raw_name))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid or missing name parameter");
        return ESP_FAIL;
    }

    char cleaned[DEVICE_NAME_MAX_LEN + 1] = {0};
    if (!validate_device_name(raw_name, cleaned, sizeof(cleaned))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                            "Label must be 0-32 printable ASCII characters");
        return ESP_FAIL;
    }

    nvs_handle_t handle;
    esp_err_t err = nvs_open("gdo_admin", NVS_READWRITE, &handle);
    if (err == ESP_OK) {
        if (cleaned[0] != '\0') {
            err = nvs_set_str(handle, DEVICE_NAME_NVS_KEY, cleaned);
        } else {
            err = nvs_erase_key(handle, DEVICE_NAME_NVS_KEY);
            if (err == ESP_ERR_NVS_NOT_FOUND) err = ESP_OK;
        }
        if (err == ESP_OK) err = nvs_commit(handle);
        nvs_close(handle);
    }
    if (err != ESP_OK) {
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }

    snprintf(s_device_name, sizeof(s_device_name), "%s", cleaned);

    char display_name[48];
    format_display_name(display_name, sizeof(display_name));
    if (s_mdns_started) {
        mdns_instance_name_set(display_name);
        mdns_service_instance_name_set("_http", "_tcp", display_name);
    }
    activity_record("settings", cleaned[0] ? "Device label saved" : "Device label reset");
    ESP_LOGI(TAG, "Device label updated via web: '%s'", display_name);

    char disp_esc[96], custom_esc[96], resp[256];
    json_escape_copy(display_name, sizeof(display_name), disp_esc, sizeof(disp_esc));
    json_escape_copy(s_device_name, sizeof(s_device_name), custom_esc, sizeof(custom_esc));
    int n = snprintf(resp, sizeof(resp), "{\"device_name\":\"%s\",\"custom_name\":\"%s\"}",
                     disp_esc, custom_esc);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, resp, (n > 0 && (size_t)n < sizeof(resp)) ? n : HTTPD_RESP_USE_STRLEN);
}

static bool read_small_form_body(httpd_req_t *req, char *buf, size_t buf_size)
{
    int len = req->content_len;
    if (len <= 0 || (size_t)len >= buf_size) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Bad request body");
        return false;
    }
    int received = 0;
    while (received < len) {
        int n = httpd_req_recv(req, buf + received, len - received);
        if (n <= 0) {
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Failed to read body");
            return false;
        }
        received += n;
    }
    buf[received] = '\0';
    return true;
}

// Body: "action=open" or "action=close"
static esp_err_t control_door_post_handler(httpd_req_t *req)
{
    if (!authorize_mutation(req)) return ESP_FAIL;
    char buf[32] = {0};
    if (!read_small_form_body(req, buf, sizeof(buf))) return ESP_FAIL;

    char action[16] = {0};
    if (!form_get_param(buf, "action", action, sizeof(action))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Missing action");
        return ESP_FAIL;
    }
    bool open_req = (strcmp(action, "open") == 0);
    bool close_req = (strcmp(action, "close") == 0);
    if (!open_req && !close_req) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Action must be open or close");
        return ESP_FAIL;
    }

    gdo_status_t st = {};
    if (gdo_get_status(&st) != ESP_OK || !st.synced) {
        httpd_resp_set_status(req, "409 Conflict");
        httpd_resp_set_type(req, "text/plain");
        httpd_resp_send(req, "Opener is not synced yet", HTTPD_RESP_USE_STRLEN);
        return ESP_FAIL;
    }

    if (close_req && st.obstruction != GDO_OBSTRUCTION_STATE_CLEAR) {
        httpd_resp_set_status(req, "409 Conflict");
        httpd_resp_set_type(req, "text/plain");
        httpd_resp_send(req,
                        st.obstruction == GDO_OBSTRUCTION_STATE_OBSTRUCTED
                            ? "Obstruction sensor is blocked"
                            : "Obstruction sensor is not clear yet",
                        HTTPD_RESP_USE_STRLEN);
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "Door %s requested via web", open_req ? "open" : "close");
    esp_err_t err = open_req ? gdo_control_open() : gdo_control_close();
    if (err == ESP_ERR_INVALID_STATE) {
        httpd_resp_set_status(req, "409 Conflict");
        httpd_resp_set_type(req, "text/plain");
        httpd_resp_send(req, "A door close warning is already in progress", HTTPD_RESP_USE_STRLEN);
        return ESP_FAIL;
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Door %s via web failed: %s", open_req ? "open" : "close", esp_err_to_name(err));
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }

    activity_record("web", open_req ? "Door open requested" : "Door close requested");
    notify_homekit_target_door_state_change(open_req ? TGT_OPEN : TGT_CLOSED);
    httpd_resp_set_type(req, "text/plain");
    return httpd_resp_send(req, open_req ? "Opening" : "Closing", HTTPD_RESP_USE_STRLEN);
}

// Body: "state=on", "state=off", or "state=toggle"
static esp_err_t control_light_post_handler(httpd_req_t *req)
{
    if (!authorize_mutation(req)) return ESP_FAIL;
    char buf[32] = {0};
    if (!read_small_form_body(req, buf, sizeof(buf))) return ESP_FAIL;

    char state[16] = {0};
    if (!form_get_param(buf, "state", state, sizeof(state))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Missing state");
        return ESP_FAIL;
    }
    bool want_on = (strcmp(state, "on") == 0);
    bool want_off = (strcmp(state, "off") == 0);
    bool want_toggle = (strcmp(state, "toggle") == 0);
    if (!want_on && !want_off && !want_toggle) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "State must be on, off, or toggle");
        return ESP_FAIL;
    }

    gdo_status_t st = {};
    if (gdo_get_status(&st) != ESP_OK || !st.synced) {
        httpd_resp_set_status(req, "409 Conflict");
        httpd_resp_set_type(req, "text/plain");
        httpd_resp_send(req, "Opener is not synced yet", HTTPD_RESP_USE_STRLEN);
        return ESP_FAIL;
    }

    esp_err_t err = want_on ? gdo_light_on() : want_off ? gdo_light_off() : gdo_light_toggle();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Light %s via web failed: %s", state, esp_err_to_name(err));
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }

    activity_record("web", want_on ? "Light turned on" : want_off ? "Light turned off" : "Light toggled");
    ESP_LOGI(TAG, "Light %s requested via web", state);
    httpd_resp_set_type(req, "text/plain");
    return httpd_resp_send(req, "OK", HTTPD_RESP_USE_STRLEN);
}

// Body: "state=lock" or "state=unlock"
static esp_err_t control_lock_post_handler(httpd_req_t *req)
{
    if (!authorize_mutation(req)) return ESP_FAIL;
    char buf[32] = {0};
    if (!read_small_form_body(req, buf, sizeof(buf))) return ESP_FAIL;

    char state[16] = {0};
    if (!form_get_param(buf, "state", state, sizeof(state))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Missing state");
        return ESP_FAIL;
    }
    bool want_lock = (strcmp(state, "lock") == 0);
    bool want_unlock = (strcmp(state, "unlock") == 0);
    if (!want_lock && !want_unlock) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "State must be lock or unlock");
        return ESP_FAIL;
    }

    gdo_status_t st = {};
    if (gdo_get_status(&st) != ESP_OK || !st.synced) {
        httpd_resp_set_status(req, "409 Conflict");
        httpd_resp_set_type(req, "text/plain");
        httpd_resp_send(req, "Opener is not synced yet", HTTPD_RESP_USE_STRLEN);
        return ESP_FAIL;
    }

    esp_err_t err = want_lock ? gdo_lock() : gdo_unlock();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Lock %s via web failed: %s", state, esp_err_to_name(err));
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }

    activity_record("web", want_lock ? "Remotes locked" : "Remotes unlocked");
    ESP_LOGI(TAG, "Lock %s requested via web", state);
    httpd_resp_set_type(req, "text/plain");
    return httpd_resp_send(req, "OK", HTTPD_RESP_USE_STRLEN);
}

// Discovers sibling blaQ diagnostics servers on the LAN via mDNS so the web UI
// can offer one-click switching between multiple garage doors.
static esp_err_t peers_get_handler(httpd_req_t *req)
{
    httpd_resp_set_type(req, "application/json");
    if (!s_mdns_started || s_ota_upload_in_progress) {
        return httpd_resp_send(req, "{\"peers\":[]}", HTTPD_RESP_USE_STRLEN);
    }

    mdns_result_t *results = nullptr;
    esp_err_t err = mdns_query_ptr("_http", "_tcp", 600, 16, &results);
    if (err != ESP_OK || !results) {
        if (results) mdns_query_results_free(results);
        return httpd_resp_send(req, "{\"peers\":[]}", HTTPD_RESP_USE_STRLEN);
    }

    char out[1536];
    size_t pos = 0;
    pos += (size_t)snprintf(out + pos, sizeof(out) - pos, "{\"peers\":[");
    int count = 0;
    char seen_hosts[8][40] = {};

    for (mdns_result_t *r = results; r && count < 8; r = r->next) {
        bool is_blaq = false;
        if (r->hostname && strncasecmp(r->hostname, DIAG_MDNS_HOSTNAME_PREFIX,
                                       strlen(DIAG_MDNS_HOSTNAME_PREFIX)) == 0) {
            is_blaq = true;
        }
        for (size_t i = 0; !is_blaq && i < r->txt_count; ++i) {
            if (r->txt[i].key && r->txt[i].value &&
                strcmp(r->txt[i].key, "app") == 0 &&
                strcmp(r->txt[i].value, "gdo-blaq") == 0) {
                is_blaq = true;
            }
        }
        if (!is_blaq || !r->hostname || r->hostname[0] == '\0') continue;
        if (strcasecmp(r->hostname, s_mdns_host) == 0) continue;

        bool dup = false;
        for (int j = 0; j < count; ++j) {
            if (strcasecmp(seen_hosts[j], r->hostname) == 0) {
                dup = true;
                break;
            }
        }
        if (dup) continue;

        char ip_str[16] = "";
        for (mdns_ip_addr_t *a = r->addr; a; a = a->next) {
            if (a->addr.type == ESP_IPADDR_TYPE_V4) {
                snprintf(ip_str, sizeof(ip_str), IPSTR, IP2STR(&a->addr.u_addr.ip4));
                break;
            }
        }

        const char *label = (r->instance_name && r->instance_name[0]) ? r->instance_name : r->hostname;
        char name_esc[96], host_esc[80];
        json_escape_copy(label, 64, name_esc, sizeof(name_esc));
        json_escape_copy(r->hostname, 48, host_esc, sizeof(host_esc));

        char item[256];
        int n = snprintf(item, sizeof(item),
                         "%s{\"name\":\"%s\",\"hostname\":\"%s.local\",\"ip\":\"%s\",\"port\":%u}",
                         count > 0 ? "," : "",
                         name_esc, host_esc, ip_str,
                         (unsigned)(r->port ? r->port : DIAG_WEB_PORT));
        if (n <= 0 || (size_t)n >= sizeof(item) || pos + (size_t)n + 4 >= sizeof(out)) {
            break;
        }
        memcpy(out + pos, item, (size_t)n);
        pos += (size_t)n;
        snprintf(seen_hosts[count], sizeof(seen_hosts[count]), "%s", r->hostname);
        ++count;
    }

    mdns_query_results_free(results);
    pos += (size_t)snprintf(out + pos, sizeof(out) - pos, "]}");
    return httpd_resp_send(req, out, (ssize_t)pos);
}

static esp_err_t favicon_get_handler(httpd_req_t *req)
{
    // No actual icon - just answer with an empty 204 instead of a 404 so
    // the browser's automatic favicon fetch doesn't spam the log on every
    // page load.
    httpd_resp_set_status(req, "204 No Content");
    return httpd_resp_send(req, NULL, 0);
}

static esp_err_t root_get_handler(httpd_req_t *req)
{
    static const char *page =
        "<!DOCTYPE html><html><head><meta charset='utf-8'>"
        "<meta name='viewport' content='width=device-width,initial-scale=1'>"
        "<title>GDO blaQ</title>"
        "<link rel='icon' href=\"data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 24 24' fill='none' stroke='%232563EB' stroke-width='2' stroke-linecap='round' stroke-linejoin='round'%3E%3Cpath d='M3 10.5L12 4l9 6.5V20a1 1 0 0 1-1 1H4a1 1 0 0 1-1-1z'/%3E%3Cpath d='M7 21v-8h10v8M7 16h10M7 18.5h10'/%3E%3C/svg%3E\">"
        "<style>"
        ":root{"
        "  --bg:#F2F5F9; --surface:#FFFFFF; --surface-2:#F8FAFC; --ink:#151C26; --muted:#5B6777; --line:#DFE6EE;"
        "  --accent:#2563EB; --accent-soft:#EBF2FF;"
        "  --good:#1E9E63; --good-soft:#E4F7EE;"
        "  --warn:#C98212; --warn-soft:#FEF3DC;"
        "  --bad:#DC3E42; --bad-soft:#FDECEC;"
        "  --shadow:0 1px 2px rgba(15,23,42,.05),0 1px 1px rgba(15,23,42,.03);"
        "  --radius:12px;"
        "}"
        "@media (prefers-color-scheme: dark){"
        "  :root{"
        "    --bg:#0F141B; --surface:#171E28; --surface-2:#1D2633; --ink:#EAF0F7; --muted:#91A0B2; --line:#273242;"
        "    --accent:#5B9BFF; --accent-soft:#1B2A42;"
        "    --good:#3ECF8E; --good-soft:#143227;"
        "    --warn:#F0B24C; --warn-soft:#382B13;"
        "    --bad:#F06D73; --bad-soft:#3A1D22;"
        "    --shadow:0 1px 3px rgba(0,0,0,.3);"
        "  }"
        "}"
        "*{box-sizing:border-box;}"
        "body{margin:0;background:var(--bg);color:var(--ink);font-family:-apple-system,BlinkMacSystemFont,\"Segoe UI\",Roboto,Helvetica,Arial,sans-serif;padding:20px 16px 56px;max-width:960px;margin-inline:auto;-webkit-font-smoothing:antialiased;}"
        ".mono{font-family:ui-monospace,SFMono-Regular,Menlo,Consolas,monospace;font-variant-numeric:tabular-nums;}"
        "header{display:flex;align-items:flex-start;justify-content:space-between;gap:14px;margin-bottom:14px;flex-wrap:wrap;}"
        ".titlebar{display:flex;align-items:center;gap:8px;flex-wrap:wrap;}"
        "header h1{font-size:21px;font-weight:700;margin:0;letter-spacing:-0.02em;}"
        ".iconbtn{display:inline-flex;align-items:center;justify-content:center;width:28px;height:28px;padding:0;border-radius:7px;border:1px solid var(--line);background:var(--surface);color:var(--muted);cursor:pointer;}"
        ".iconbtn:hover{border-color:var(--accent);color:var(--accent);}"
        "header .sub{display:flex;align-items:center;gap:8px;flex-wrap:wrap;color:var(--muted);font-size:12.5px;margin-top:4px;}"
        "header .sub a{color:var(--accent);text-decoration:none;font-weight:500;}"
        "header .sub a:hover{text-decoration:underline;}"
        "header .id{display:flex;flex-direction:column;align-items:flex-end;gap:5px;font-size:12px;color:var(--muted);}"
        ".hdrbadges{display:flex;align-items:center;gap:6px;flex-wrap:wrap;justify-content:flex-end;}"
        ".chip{display:inline-flex;align-items:center;gap:5px;padding:3px 9px;border-radius:999px;font-size:11.5px;font-weight:600;border:1px solid var(--line);background:var(--surface);color:var(--muted);cursor:pointer;}"
        ".chip:hover{border-color:var(--accent);color:var(--accent);}"
        ".chip.unlocked{background:var(--good-soft);border-color:transparent;color:var(--good);}"
        ".peerbar{display:flex;align-items:center;gap:7px;flex-wrap:wrap;margin-bottom:16px;padding:8px 12px;background:var(--surface);border:1px solid var(--line);border-radius:10px;box-shadow:var(--shadow);}"
        ".peerbar .plabel{font-size:11px;font-weight:650;text-transform:uppercase;letter-spacing:0.06em;color:var(--muted);margin-right:2px;}"
        ".peer{display:inline-flex;align-items:center;gap:6px;padding:4px 10px;border-radius:999px;font-size:12.5px;font-weight:600;text-decoration:none;border:1px solid var(--line);background:var(--surface-2);color:var(--ink);transition:border-color .15s,background .15s;}"
        ".peer:hover{border-color:var(--accent);color:var(--accent);}"
        ".peer.active{background:var(--accent-soft);border-color:var(--accent);color:var(--accent);cursor:default;}"
        ".peer .dot{width:7px;height:7px;border-radius:50%;background:currentColor;}"
        ".peerbar .spacer{flex:1;}"
        ".peeract{font-size:11.5px;padding:3px 8px;border-radius:6px;}"
        ".banner{background:var(--warn-soft);border:1px solid var(--warn);color:var(--ink);border-radius:var(--radius);padding:13px 16px;margin-bottom:14px;display:none;}"
        ".banner h2{font-size:13px;font-weight:700;margin:0 0 4px;color:var(--warn);}"
        ".banner p{margin:0 0 10px;font-size:13px;line-height:1.45;}"
        ".banner.bad{background:var(--bad-soft);border-color:var(--bad);}"
        ".banner.bad h2{color:var(--bad);}"
        ".banner.info{background:var(--accent-soft);border-color:var(--accent);}"
        ".banner.info h2{color:var(--accent);}"
        ".grid{display:grid;grid-template-columns:1fr;gap:14px;}"
        "@media (min-width:740px){.grid{grid-template-columns:1fr 1fr;} .grid>.full{grid-column:1 / -1;}}"
        ".card{background:var(--surface);border:1px solid var(--line);border-radius:var(--radius);padding:16px 18px;box-shadow:var(--shadow);}"
        ".card h2{font-size:11px;font-weight:700;text-transform:uppercase;letter-spacing:0.07em;color:var(--muted);margin:0 0 12px;display:flex;align-items:center;justify-content:space-between;gap:8px;}"
        ".row{display:flex;align-items:center;justify-content:space-between;gap:12px;padding:8px 0;border-bottom:1px solid var(--line);}"
        ".row:last-child{border-bottom:none;}"
        ".row .label{display:flex;align-items:center;gap:9px;font-size:13.5px;color:var(--ink);}"
        ".row .label .ic{width:17px;height:17px;display:inline-flex;align-items:center;justify-content:center;color:var(--muted);flex:none;}"
        ".row .value{font-size:13px;color:var(--muted);text-align:right;}"
        ".row .value.mono{color:var(--ink);}"
        ".row .value.warn{color:var(--warn);font-weight:650;}"
        ".pill{display:inline-flex;align-items:center;gap:6px;padding:3px 10px;border-radius:999px;font-size:12px;font-weight:650;white-space:nowrap;}"
        ".pill::before{content:\"\";width:6px;height:6px;border-radius:50%;background:currentColor;}"
        ".pill.good{background:var(--good-soft);color:var(--good);}"
        ".pill.warn{background:var(--warn-soft);color:var(--warn);}"
        ".pill.bad{background:var(--bad-soft);color:var(--bad);}"
        ".pill.neutral{background:var(--accent-soft);color:var(--accent);}"
        ".pill.off{background:var(--line);color:var(--muted);}"
        ".pill.live::before{animation:pulse 2s infinite;}"
        "@keyframes pulse{0%,100%{opacity:1;}50%{opacity:.35;}}"
        ".overview{display:grid;grid-template-columns:1fr;gap:12px;}"
        "@media (min-width:540px){.overview{grid-template-columns:repeat(3,1fr);}}"
        ".tile{background:var(--surface-2);border:1px solid var(--line);border-radius:10px;padding:16px 14px 14px;display:flex;flex-direction:column;align-items:center;text-align:center;gap:8px;transition:border-color .15s,background .15s;}"
        ".tile.lit{border-color:var(--warn);background:var(--warn-soft);}"
        ".tile.open{border-color:var(--accent);}"
        ".tile.moving{border-color:var(--warn);}"
        ".tile .svgbox{width:38px;height:38px;display:flex;align-items:center;justify-content:center;color:var(--muted);}"
        ".tile.lit .svgbox{color:var(--warn);}"
        ".tile.open .svgbox{color:var(--accent);}"
        ".tile.closed .svgbox{color:var(--good);}"
        ".tile.locked .svgbox{color:var(--good);}"
        ".tile .name{font-size:11px;font-weight:700;color:var(--muted);text-transform:uppercase;letter-spacing:0.06em;}"
        ".tile .actbtn{width:100%;margin-top:4px;padding:7px 10px;font-size:12.5px;}"
        ".tile .actmsg{font-size:11.5px;color:var(--muted);min-height:15px;}"
        ".sig{display:inline-flex;align-items:flex-end;gap:2px;height:12px;margin-right:6px;vertical-align:middle;}"
        ".sig i{display:block;width:3px;border-radius:1px;background:var(--line);}"
        ".sig i.on{background:var(--good);}"
        ".sig.mid i.on{background:var(--warn);}"
        ".sig.low i.on{background:var(--bad);}"
        ".switch{position:relative;display:inline-block;width:40px;height:23px;flex:none;}"
        ".switch input{opacity:0;width:0;height:0;}"
        ".switch .track{position:absolute;inset:0;background:var(--line);border-radius:999px;cursor:pointer;transition:background .15s ease;}"
        ".switch .track::before{content:\"\";position:absolute;width:17px;height:17px;left:3px;top:3px;border-radius:50%;background:var(--surface);box-shadow:0 1px 2px rgba(0,0,0,.25);transition:transform .15s ease;}"
        ".switch input:checked+.track{background:var(--accent);}"
        ".switch input:checked+.track::before{transform:translateX(17px);}"
        ".switch input:focus-visible+.track{outline:2px solid var(--accent);outline-offset:2px;}"
        "@media (prefers-reduced-motion:reduce){.switch .track,.switch .track::before,.pill.live::before{transition:none;animation:none;}}"
        "button{font-family:inherit;font-size:13px;font-weight:600;border-radius:7px;padding:7px 13px;cursor:pointer;border:1px solid var(--line);background:var(--surface);color:var(--ink);transition:border-color .15s,background .15s,opacity .15s;}"
        "button:hover:not(:disabled){border-color:var(--accent);}"
        "button:focus-visible{outline:2px solid var(--accent);outline-offset:2px;}"
        "button.primary{background:var(--accent);border-color:var(--accent);color:#fff;}"
        "button.primary:hover:not(:disabled){filter:brightness(1.08);}"
        "button.ghost-danger{background:transparent;border-color:var(--bad);color:var(--bad);}"
        "button.ghost-danger:hover:not(:disabled){background:var(--bad-soft);}"
        "button:disabled{opacity:.45;cursor:not-allowed;}"
        "input[type=\"number\"],input[type=\"time\"],input[type=\"text\"],input[type=\"search\"],input[type=\"file\"],input[type=\"password\"],select{font-family:inherit;font-size:13px;border:1px solid var(--line);border-radius:7px;padding:6px 9px;background:var(--surface-2);color:var(--ink);}"
        "input[type=\"number\"]{width:68px;}"
        "input[type=\"text\"]{width:196px;max-width:100%;}"
        "select{max-width:220px;}"
        "input[type=\"password\"]{width:100%;margin-top:8px;}"
        "#pwPromptOverlay{display:none;position:fixed;inset:0;background:rgba(0,0,0,.55);backdrop-filter:blur(2px);z-index:1000;align-items:center;justify-content:center;padding:16px;}"
        "#pwPromptOverlay .card{width:320px;max-width:100%;}"
        "#pwPromptOverlay .btnrow{justify-content:flex-end;margin-top:12px;}"
        ".btnrow{display:flex;align-items:center;gap:8px;flex-wrap:wrap;}"
        ".hint{font-size:12px;color:var(--muted);margin-top:8px;line-height:1.5;}"
        ".dropzone{border:1.5px dashed var(--line);border-radius:8px;padding:10px 12px;background:var(--surface-2);transition:border-color .15s,background .15s;}"
        ".dropzone.drag{border-color:var(--accent);background:var(--accent-soft);}"
        ".progress{height:8px;border-radius:999px;background:var(--line);overflow:hidden;margin:10px 0 4px;display:none;}"
        ".progress>div{height:100%;background:var(--accent);width:0%;transition:width .15s linear;}"
        ".divider{border-top:1px dashed var(--line);margin:13px 0;}"
        ".peerlist{display:flex;flex-direction:column;gap:6px;margin-top:6px;}"
        ".peeritem{display:flex;align-items:center;justify-content:space-between;gap:8px;padding:7px 10px;border:1px solid var(--line);border-radius:8px;background:var(--surface-2);font-size:12.5px;}"
        ".peeritem a{color:var(--accent);font-weight:600;text-decoration:none;}"
        ".peeritem a:hover{text-decoration:underline;}"
        ".peeritem .meta{color:var(--muted);font-size:11.5px;}"
        ".logbar{display:flex;align-items:center;justify-content:space-between;margin-bottom:10px;gap:8px;flex-wrap:wrap;}"
        ".logtools{display:flex;align-items:center;gap:6px;flex-wrap:wrap;margin-bottom:10px;}"
        ".logtools input[type=\"search\"]{flex:1;min-width:150px;}"
        "pre.log{background:#0E131A;color:#C6D4E4;font-size:11.5px;line-height:1.55;padding:12px 14px;border-radius:8px;max-height:360px;overflow:auto;margin:0;white-space:pre-wrap;word-break:break-all;border:1px solid var(--line);}"
        ".l-err{color:#FF7B82;}"
        ".l-warn{color:#F5C16C;}"
        ".l-info{color:#8CE9B5;}"
        ".l-dbg{color:#8898AC;}"
        "label.chk{display:flex;align-items:center;gap:6px;font-size:12.5px;color:var(--muted);cursor:pointer;}"
        "</style></head><body>"
        "<header>"
        "  <div>"
        "    <div class=\"titlebar\">"
        "      <h1 id=\"hdrTitle\">GDO blaQ</h1>"
        "      <button class=\"iconbtn\" title=\"Rename device label\" onclick=\"focusDeviceName()\">"
        "        <svg width=\"14\" height=\"14\" viewBox=\"0 0 24 24\" fill=\"none\" stroke=\"currentColor\" stroke-width=\"2\" stroke-linecap=\"round\" stroke-linejoin=\"round\"><path d=\"M12 20h9\"/><path d=\"M16.5 3.5a2.1 2.1 0 0 1 3 3L7 19l-4 1 1-4Z\"/></svg>"
        "      </button>"
        "    </div>"
        "    <div class=\"sub\">"
        "      <span id=\"hdrProtocol\">Loading&hellip;</span>"
        "      <span>&middot;</span>"
        "      <a id=\"hdrHostLink\" class=\"mono\" href=\"#\">&hellip;</a>"
        "    </div>"
        "  </div>"
        "  <div class=\"id\">"
        "    <div class=\"hdrbadges\">"
        "      <span id=\"connPill\" class=\"pill off\">Connecting</span>"
        "      <button id=\"authChip\" class=\"chip\" onclick=\"toggleAuthSession()\" title=\"Admin password session for this tab\">Locked</button>"
        "    </div>"
        "    <div><span id=\"hdrUptime\">&nbsp;</span> &middot; <span class=\"mono\" id=\"hdrVersion\">&nbsp;</span></div>"
        "  </div>"
        "</header>"
        "<div id=\"peerBar\" class=\"peerbar\">"
        "  <span class=\"plabel\">Doors</span>"
        "  <span id=\"peerPills\" style=\"display:inline-flex;align-items:center;gap:6px;flex-wrap:wrap;\"></span>"
        "  <span class=\"spacer\"></span>"
        "  <button class=\"peeract\" onclick=\"scanPeers(true)\" id=\"btnScanPeers\">Scan LAN</button>"
        "  <button class=\"peeract\" onclick=\"addBookmarkPeer()\">+ Bookmark</button>"
        "</div>"
        "<div id=\"reconnectBanner\" class=\"banner info\">"
        "  <h2>Reconnecting&hellip;</h2>"
        "  <p id=\"reconnectMsg\" style=\"margin:0;\">Waiting for the device to come back online.</p>"
        "</div>"
        "<div id=\"pwSetupBanner\" class=\"banner\">"
        "  <h2>Set Admin Password</h2>"
        "  <p>No admin password is set yet. Set one to enable door controls, label changes, firmware updates, and log access.</p>"
        "  <button class=\"primary\" onclick=\"setupAdminPassword()\">Set Admin Password</button>"
        "</div>"
        "<div id=\"pairingFaultBanner\" class=\"banner bad\">"
        "  <h2>Opener Not Syncing</h2>"
        "  <p style=\"margin:0;\">This device has not been able to sync with the garage door opener for a long time. "
        "It may have lost its pairing &mdash; check the opener's paired device list, or re-run Learn to pair this device again.</p>"
        "</div>"
        "<div id=\"pwPromptOverlay\">"
        "  <div class=\"card\">"
        "    <div id=\"pwPromptLabel\" style=\"font-weight:600;font-size:14px;\">Enter the admin password:</div>"
        "    <input type=\"password\" id=\"pwPromptInput\" autocomplete=\"off\">"
        "    <div class=\"hint\">Remembered for this browser tab only (cleared when closed or locked).</div>"
        "    <div class=\"btnrow\">"
        "      <button onclick=\"pwPromptCancel()\">Cancel</button>"
        "      <button class=\"primary\" onclick=\"pwPromptSubmit()\">OK</button>"
        "    </div>"
        "  </div>"
        "</div>"
        "<div class=\"grid\">"
        "  <div class=\"card full\">"
        "    <h2>Overview <span id=\"syncBadge\" class=\"hint\" style=\"margin:0;text-transform:none;letter-spacing:0;\"></span></h2>"
        "    <div class=\"overview\">"
        "      <div class=\"tile\" id=\"tileDoor\">"
        "        <div class=\"svgbox\" id=\"svgDoor\">"
        "          <svg width=\"34\" height=\"34\" viewBox=\"0 0 24 24\" fill=\"none\" stroke=\"currentColor\" stroke-width=\"1.8\" stroke-linecap=\"round\" stroke-linejoin=\"round\"><path d=\"M3 10.5L12 4l9 6.5V20a1 1 0 0 1-1 1H4a1 1 0 0 1-1-1z\"/><path d=\"M7 21v-8h10v8\"/><path id=\"svgDoorSlats\" d=\"M7 15.7h10M7 18.4h10\"/></svg>"
        "        </div>"
        "        <div class=\"name\">Garage Door</div>"
        "        <span id=\"pillDoor\" class=\"pill off\">&hellip;</span>"
        "        <button id=\"btnDoor\" class=\"actbtn\" onclick=\"controlDoor()\" disabled>Door</button>"
        "        <div id=\"msgDoor\" class=\"actmsg\"></div>"
        "      </div>"
        "      <div class=\"tile\" id=\"tileLight\">"
        "        <div class=\"svgbox\" id=\"svgLight\">"
        "          <svg width=\"34\" height=\"34\" viewBox=\"0 0 24 24\" fill=\"none\" stroke=\"currentColor\" stroke-width=\"1.8\" stroke-linecap=\"round\" stroke-linejoin=\"round\"><path d=\"M9 18h6\"/><path d=\"M10 22h4\"/><path d=\"M12 2a7 7 0 0 0-4 12.7c.6.5 1 1.3 1 2.3h6c0-1 .4-1.8 1-2.3A7 7 0 0 0 12 2z\"/></svg>"
        "        </div>"
        "        <div class=\"name\">Light</div>"
        "        <span id=\"pillLight\" class=\"pill off\">&hellip;</span>"
        "        <button id=\"btnLight\" class=\"actbtn\" onclick=\"controlLight()\" disabled>Light</button>"
        "        <div id=\"msgLight\" class=\"actmsg\"></div>"
        "      </div>"
        "      <div class=\"tile\" id=\"tileLock\">"
        "        <div class=\"svgbox\" id=\"svgLock\">"
        "          <svg width=\"34\" height=\"34\" viewBox=\"0 0 24 24\" fill=\"none\" stroke=\"currentColor\" stroke-width=\"1.8\" stroke-linecap=\"round\" stroke-linejoin=\"round\"><rect x=\"5\" y=\"11\" width=\"14\" height=\"10\" rx=\"2\"/><path id=\"svgLockShackle\" d=\"M8 11V7a4 4 0 0 1 8 0v4\"/></svg>"
        "        </div>"
        "        <div class=\"name\">Remote Lock</div>"
        "        <span id=\"pillLock\" class=\"pill off\">&hellip;</span>"
        "        <button id=\"btnLock\" class=\"actbtn\" onclick=\"controlLock()\" disabled>Lock</button>"
        "        <div id=\"msgLock\" class=\"actmsg\"></div>"
        "      </div>"
        "    </div>"
        "  </div>"
        "  <div class=\"card\">"
        "    <h2>Sensors</h2>"
        "    <div class=\"row\"><div class=\"label\"><span class=\"ic\"><svg width=\"16\" height=\"16\" viewBox=\"0 0 24 24\" fill=\"none\" stroke=\"currentColor\" stroke-width=\"2\"><path d=\"M10.3 3.9L1.8 18a2 2 0 0 0 1.7 3h17a2 2 0 0 0 1.7-3L13.7 3.9a2 2 0 0 0-3.4 0z\"/><line x1=\"12\" y1=\"9\" x2=\"12\" y2=\"13\"/><line x1=\"12\" y1=\"17\" x2=\"12.01\" y2=\"17\"/></svg></span>Obstruction</div><span id=\"pillObstruction\" class=\"pill off\">&hellip;</span></div>"
        "    <div class=\"row\"><div class=\"label\"><span class=\"ic\"><svg width=\"16\" height=\"16\" viewBox=\"0 0 24 24\" fill=\"none\" stroke=\"currentColor\" stroke-width=\"2\"><path d=\"M5 12.5a11 11 0 0 1 14 0\"/><path d=\"M8.5 16a6 6 0 0 1 7 0\"/><circle cx=\"12\" cy=\"19\" r=\"1\"/></svg></span>Motion</div><span id=\"pillMotion\" class=\"pill off\">&hellip;</span></div>"
        "    <div class=\"row\"><div class=\"label\"><span class=\"ic\"><svg width=\"16\" height=\"16\" viewBox=\"0 0 24 24\" fill=\"none\" stroke=\"currentColor\" stroke-width=\"2\"><rect x=\"2\" y=\"7\" width=\"18\" height=\"10\" rx=\"2\"/><line x1=\"22\" y1=\"11\" x2=\"22\" y2=\"13\"/></svg></span>Battery</div><span id=\"pillBattery\" class=\"pill off\">&hellip;</span></div>"
        "    <div class=\"row\"><div class=\"label\"><span class=\"ic\"><svg width=\"16\" height=\"16\" viewBox=\"0 0 24 24\" fill=\"none\" stroke=\"currentColor\" stroke-width=\"2\"><polyline points=\"17 1 21 5 17 9\"/><path d=\"M3 11V9a4 4 0 0 1 4-4h14\"/><polyline points=\"7 23 3 19 7 15\"/><path d=\"M21 13v2a4 4 0 0 1-4 4H3\"/></svg></span>Openings</div><span id=\"valOpenings\" class=\"value mono\">&hellip;</span></div>"
        "  </div>"
        "  <div class=\"card\">"
        "    <h2>System</h2>"
        "    <div class=\"row\"><div class=\"label\"><span class=\"ic\"><svg width=\"16\" height=\"16\" viewBox=\"0 0 24 24\" fill=\"none\" stroke=\"currentColor\" stroke-width=\"2\"><path d=\"M5 12.55a11 11 0 0 1 14.08 0\"/><path d=\"M1.42 9a16 16 0 0 1 21.16 0\"/><path d=\"M8.53 16.11a6 6 0 0 1 6.95 0\"/><circle cx=\"12\" cy=\"20\" r=\"1\"/></svg></span>Wi-Fi Signal</div><span class=\"value mono\"><span id=\"sigBars\" class=\"sig\"><i style=\"height:4px\"></i><i style=\"height:6px\"></i><i style=\"height:9px\"></i><i style=\"height:12px\"></i></span><span id=\"valWifi\">&hellip;</span></span></div>"
        "    <div class=\"row\"><div class=\"label\"><span class=\"ic\"><svg width=\"16\" height=\"16\" viewBox=\"0 0 24 24\" fill=\"none\" stroke=\"currentColor\" stroke-width=\"2\"><circle cx=\"12\" cy=\"12\" r=\"10\"/><line x1=\"2\" y1=\"12\" x2=\"22\" y2=\"12\"/><path d=\"M12 2a15.3 15.3 0 0 1 4 10 15.3 15.3 0 0 1-4 10 15.3 15.3 0 0 1-4-10 15.3 15.3 0 0 1 4-10z\"/></svg></span>IP / Host</div><span class=\"value mono\"><span id=\"valIp\">&hellip;</span> <span id=\"valDevId\" style=\"color:var(--muted)\"></span></span></div>"
        "    <div class=\"row\"><div class=\"label\"><span class=\"ic\"><svg width=\"16\" height=\"16\" viewBox=\"0 0 24 24\" fill=\"none\" stroke=\"currentColor\" stroke-width=\"2\"><path d=\"M3 9l9-7 9 7v11a2 2 0 0 1-2 2H5a2 2 0 0 1-2-2z\"/></svg></span>HomeKit Sessions</div><span id=\"valHap\" class=\"value mono\">&hellip;</span></div>"
        "    <div class=\"row\"><div class=\"label\"><span class=\"ic\"><svg width=\"16\" height=\"16\" viewBox=\"0 0 24 24\" fill=\"none\" stroke=\"currentColor\" stroke-width=\"2\"><rect x=\"4\" y=\"4\" width=\"16\" height=\"16\" rx=\"2\"/><rect x=\"9\" y=\"9\" width=\"6\" height=\"6\"/></svg></span>Free Heap</div><span id=\"valHeap\" class=\"value mono\">&hellip;</span></div>"
        "    <div class=\"row\"><div class=\"label\"><span class=\"ic\"><svg width=\"16\" height=\"16\" viewBox=\"0 0 24 24\" fill=\"none\" stroke=\"currentColor\" stroke-width=\"2\"><polyline points=\"22 12 18 12 15 21 9 3 6 12 2 12\"/></svg></span>RX Errors</div><span id=\"valRxErr\" class=\"value mono\">&hellip;</span></div>"
        "    <div class=\"row\"><div class=\"label\"><span class=\"ic\"><svg width=\"16\" height=\"16\" viewBox=\"0 0 24 24\" fill=\"none\" stroke=\"currentColor\" stroke-width=\"2\"><polyline points=\"1 4 1 10 7 10\"/><path d=\"M3.51 15a9 9 0 1 0 2.13-9.36L1 10\"/></svg></span>Last Reset</div><span id=\"valReset\" class=\"value\">&hellip;</span></div>"
        "  </div>"
        "  <div class=\"card\">"
        "    <h2>Auto-Close</h2>"
        "    <div class=\"row\">"
        "      <div class=\"label\">Enabled</div>"
        "      <label class=\"switch\"><input type=\"checkbox\" id=\"acEnabled\"><span class=\"track\"></span></label>"
        "    </div>"
        "    <div class=\"row\">"
        "      <div class=\"label\">Close after</div>"
        "      <span class=\"value mono\"><input type=\"number\" id=\"acMinutes\" min=\"1\" max=\"1440\" value=\"60\"> min</span>"
        "    </div>"
        "    <div class=\"row\">"
        "      <div class=\"label\">Beep before closing</div>"
        "      <label class=\"switch\"><input type=\"checkbox\" id=\"pcBuzzer\" checked onchange=\"savePreCloseBuzzer(this)\"><span class=\"track\"></span></label>"
        "    </div>"
        "    <div class=\"hint\">Applies to closes from HomeKit, this dashboard, auto-close, and scheduled close. Turning beep off keeps the 5-second light warning and cancel window.</div>"
        "    <div class=\"divider\"></div>"
        "    <div class=\"btnrow\">"
        "      <button class=\"primary\" onclick=\"saveAutoClose()\">Save</button>"
        "      <button onclick=\"refreshAutoCloseFields()\">Refresh</button>"
        "      <span id=\"acStatus\" class=\"hint\" style=\"margin:0;\"></span>"
        "    </div>"
        "    <div id=\"acCountdown\" class=\"hint\"></div>"
        "  </div>"
        "  <div class=\"card\">"
        "    <h2>Scheduled Close</h2>"
        "    <div class=\"row\">"
        "      <div class=\"label\">Enabled</div>"
        "      <label class=\"switch\"><input type=\"checkbox\" id=\"scEnabled\"><span class=\"track\"></span></label>"
        "    </div>"
        "    <div class=\"row\">"
        "      <div class=\"label\">Close at</div>"
        "      <span class=\"value mono\"><input type=\"time\" id=\"scTime\" value=\"23:00\"></span>"
        "    </div>"
        "    <div class=\"row\">"
        "      <div class=\"label\">Timezone</div>"
        "      <select id=\"scTzPreset\" onchange=\"onTzPresetChange()\">"
        "        <option value=\"EST5EDT,M3.2.0,M11.1.0\">US Eastern (New York)</option>"
        "        <option value=\"CST6CDT,M3.2.0,M11.1.0\">US Central (Chicago)</option>"
        "        <option value=\"MST7MDT,M3.2.0,M11.1.0\">US Mountain (Denver)</option>"
        "        <option value=\"MST7\">Arizona (Phoenix, no DST)</option>"
        "        <option value=\"PST8PDT,M3.2.0,M11.1.0\">US Pacific (Los Angeles)</option>"
        "        <option value=\"AKST9AKDT,M3.2.0,M11.1.0\">Alaska (Anchorage)</option>"
        "        <option value=\"HST10\">Hawaii (Honolulu)</option>"
        "        <option value=\"GMT0BST,M3.5.0/1,M10.5.0\">UK (London)</option>"
        "        <option value=\"CET-1CEST,M3.5.0,M10.5.0/3\">Central Europe (Paris/Berlin)</option>"
        "        <option value=\"AEST-10AEDT,M10.1.0,M4.1.0/3\">Australia Eastern (Sydney)</option>"
        "        <option value=\"AWST-8\">Australia Western (Perth)</option>"
        "        <option value=\"NZST-12NZDT,M9.5.0,M4.1.0/3\">New Zealand (Auckland)</option>"
        "        <option value=\"UTC0\">UTC</option>"
        "        <option value=\"__custom__\">Custom POSIX TZ&hellip;</option>"
        "      </select>"
        "    </div>"
        "    <div class=\"row\" id=\"scTzCustomRow\" style=\"display:none;\">"
        "      <div class=\"label\">POSIX TZ</div>"
        "      <span class=\"value mono\"><input type=\"text\" id=\"scTz\" maxlength=\"63\" placeholder=\"EST5EDT,M3.2.0,M11.1.0\"></span>"
        "    </div>"
        "    <div class=\"divider\"></div>"
        "    <div class=\"btnrow\">"
        "      <button class=\"primary\" onclick=\"saveSchedule()\">Save</button>"
        "      <button onclick=\"useBrowserTz()\">Detect timezone</button>"
        "      <span id=\"scStatus\" class=\"hint\" style=\"margin:0;\"></span>"
        "    </div>"
        "    <div id=\"scInfo\" class=\"hint\"></div>"
        "  </div>"
        "  <div class=\"card\">"
        "    <h2>Device &amp; Label</h2>"
        "    <div class=\"row\">"
        "      <div class=\"label\">Label</div>"
        "      <input type=\"text\" id=\"devNameInput\" maxlength=\"32\" placeholder=\"e.g. Single Garage Door\" onkeydown=\"if(event.key==='Enter')saveDeviceName()\">"
        "    </div>"
        "    <div class=\"hint\">Shown in this dashboard, browser tab, downloaded log filenames, and mDNS service name. HomeKit accessory names remain managed in Apple Home.</div>"
        "    <div class=\"btnrow\" style=\"margin-top:10px;\">"
        "      <button class=\"primary\" onclick=\"saveDeviceName()\">Save label</button>"
        "      <button onclick=\"clearDeviceName()\">Reset default</button>"
        "      <span id=\"devNameStatus\" class=\"hint\" style=\"margin:0;\"></span>"
        "    </div>"
        "    <div class=\"divider\"></div>"
        "    <div style=\"display:flex;align-items:center;justify-content:space-between;margin-bottom:6px;\">"
        "      <span style=\"font-size:11px;font-weight:700;text-transform:uppercase;letter-spacing:0.06em;color:var(--muted);\">Other Doors on LAN</span>"
        "      <span id=\"peerScanStatus\" class=\"hint\" style=\"margin:0;\"></span>"
        "    </div>"
        "    <div id=\"peerList\" class=\"peerlist\"></div>"
        "    <div class=\"divider\"></div>"
        "    <div class=\"btnrow\">"
        "      <button onclick=\"changePassword()\">Change admin password</button>"
        "    </div>"
        "  </div>"
        "  <div class=\"card\">"
        "    <h2>Firmware</h2>"
        "    <div class=\"row\"><div class=\"label\">Running</div><span class=\"value mono\"><span id=\"fwPartition\">?</span> &middot; <span id=\"fwVersion\">?</span></span></div>"
        "    <div class=\"row\"><div class=\"label\">Other slot</div><span class=\"value mono\"><span id=\"fwOtherPartition\">?</span> &middot; <span id=\"fwOtherVersion\">?</span></span></div>"
        "    <div class=\"divider\"></div>"
        "    <div id=\"fwDropZone\" class=\"dropzone\">"
        "      <div id=\"fwUploadRow\" class=\"btnrow\">"
        "        <input type=\"file\" id=\"fwFile\" accept=\".bin\" style=\"flex:1;min-width:140px;\">"
        "        <button class=\"primary\" onclick=\"uploadFirmware()\">Upload</button>"
        "      </div>"
        "      <div id=\"fwProgressWrap\" class=\"progress\"><div id=\"fwProgressBar\"></div></div>"
        "      <div id=\"fwConfirmRow\" class=\"btnrow\" style=\"display:none;margin-top:8px;\">"
        "        <button class=\"primary\" onclick=\"confirmFirmware()\">Confirm &amp; Reboot</button>"
        "        <button onclick=\"cancelFirmware()\">Cancel</button>"
        "      </div>"
        "      <div id=\"fwStatus\" class=\"hint\" style=\"margin-top:6px;\">Choose or drag a .bin image to stage an OTA update.</div>"
        "    </div>"
        "    <div class=\"divider\"></div>"
        "    <button id=\"fwRollbackButton\" class=\"ghost-danger\" onclick=\"rollbackFirmware()\">Roll back to other slot</button>"
        "    <div id=\"fwRollbackStatus\" class=\"hint\"></div>"
        "  </div>"
        "  <div class=\"card full\">"
        "    <div class=\"logbar\">"
        "      <h2 style=\"margin:0;\">Recent Activity</h2>"
        "      <div class=\"btnrow\">"
        "        <button onclick=\"loadActivity()\">Load recent events</button>"
        "      </div>"
        "    </div>"
        "    <pre id=\"activity\" class=\"log\" style=\"max-height:200px;\">Authenticate to view recent events.</pre>"
        "  </div>"
        "  <div class=\"card full\">"
        "    <div class=\"logbar\">"
        "      <h2 style=\"margin:0;\">Log <span id=\"loginfo\" class=\"hint\" style=\"margin:0;text-transform:none;letter-spacing:0;\"></span></h2>"
        "      <div class=\"btnrow\">"
        "        <button onclick=\"refresh(true)\">Refresh now</button>"
        "        <button onclick=\"copyLogs()\" id=\"btnCopyLog\">Copy</button>"
        "        <button onclick=\"downloadLogs()\">Download</button>"
        "        <button class=\"ghost-danger\" onclick=\"restartDevice()\">Restart device</button>"
        "        <label class=\"chk\"><input type=\"checkbox\" id=\"auto\" checked> auto-refresh</label>"
        "      </div>"
        "    </div>"
        "    <div class=\"logtools\">"
        "      <input type=\"search\" id=\"logSearch\" placeholder=\"Filter log lines (e.g. HOMEKIT, Light, gdolib)...\" oninput=\"renderLogView()\">"
        "      <select id=\"logLevel\" onchange=\"renderLogView()\">"
        "        <option value=\"all\">All levels</option>"
        "        <option value=\"info\">Info+</option>"
        "        <option value=\"warn\">Warn+</option>"
        "        <option value=\"err\">Errors only</option>"
        "      </select>"
        "    </div>"
        "    <pre id=\"log\" class=\"log\">Loading...</pre>"
        "  </div>"
        "</div>"
        "<script>"
        "const SESSION_KEY = 'gdo_admin_token';"
        "const BOOKMARK_KEY = 'gdo_peer_bookmarks';"
        "let adminToken = '';"
        "try{ if(typeof sessionStorage !== 'undefined') adminToken = sessionStorage.getItem(SESSION_KEY) || ''; }catch(e){}"
        "function setAdminToken(tok){"
        "  adminToken = tok || '';"
        "  try{ if(typeof sessionStorage !== 'undefined'){ if(adminToken) sessionStorage.setItem(SESSION_KEY, adminToken); else sessionStorage.removeItem(SESSION_KEY); } }catch(e){}"
        "  updateAuthChip();"
        "}"
        "function updateAuthChip(){"
        "  const el = document.getElementById('authChip');"
        "  if(!el) return;"
        "  if(adminToken){ el.textContent = 'Unlocked'; el.className = 'chip unlocked'; }"
        "  else { el.textContent = 'Locked'; el.className = 'chip'; }"
        "}"
        "async function toggleAuthSession(){"
        "  if(adminToken){"
        "    setAdminToken('');"
        "    rawLogText = '';"
        "    document.getElementById('log').textContent = 'Locked. Click Locked above or Refresh now to enter your admin password and view logs.';"
        "    document.getElementById('loginfo').textContent = '';"
        "    return;"
        "  }"
        "  const tok = await askPassword('Enter the admin password:');"
        "  if(tok){ setAdminToken(tok); refresh(false); }"
        "}"
        "let pwPromptResolve = null;"
        "function askPassword(label){"
        "  return new Promise(resolve=>{"
        "    pwPromptResolve = resolve;"
        "    document.getElementById('pwPromptLabel').textContent = label;"
        "    const input = document.getElementById('pwPromptInput');"
        "    input.value = '';"
        "    document.getElementById('pwPromptOverlay').style.display = 'flex';"
        "    setTimeout(()=>input.focus(), 0);"
        "  });"
        "}"
        "function pwPromptFinish(value){"
        "  document.getElementById('pwPromptOverlay').style.display = 'none';"
        "  const resolve = pwPromptResolve; pwPromptResolve = null;"
        "  if(resolve) resolve(value);"
        "}"
        "function pwPromptSubmit(){ pwPromptFinish(document.getElementById('pwPromptInput').value || ''); }"
        "function pwPromptCancel(){ pwPromptFinish(null); }"
        "document.addEventListener('DOMContentLoaded', ()=>{"
        "  updateAuthChip();"
        "  const inp = document.getElementById('pwPromptInput');"
        "  if(inp && typeof inp.addEventListener === 'function'){"
        "    inp.addEventListener('keydown', e=>{"
        "      if(e.key==='Enter') pwPromptSubmit();"
        "      if(e.key==='Escape') pwPromptCancel();"
        "    });"
        "  }"
        "  const dz = document.getElementById('fwDropZone');"
        "  if(dz && typeof dz.addEventListener === 'function'){"
        "    dz.addEventListener('dragover', e=>{ e.preventDefault(); dz.className = 'dropzone drag'; });"
        "    dz.addEventListener('dragleave', ()=>{ dz.className = 'dropzone'; });"
        "    dz.addEventListener('drop', e=>{"
        "      e.preventDefault(); dz.className = 'dropzone';"
        "      if(e.dataTransfer && e.dataTransfer.files && e.dataTransfer.files.length){"
        "        document.getElementById('fwFile').files = e.dataTransfer.files;"
        "        document.getElementById('fwStatus').textContent = 'Selected ' + e.dataTransfer.files[0].name + ' - click Upload.';"
        "      }"
        "    });"
        "  }"
        "  scanPeers(false);"
        "});"
        "async function authHeaders(){"
        "  if(!adminToken){"
        "    const tok = await askPassword('Enter the admin password:') || '';"
        "    if(tok) setAdminToken(tok);"
        "  }"
        "  return {'X-GDO-Token':adminToken};"
        "}"
        "async function setupAdminPassword(){"
        "  const pw1 = await askPassword('Set an admin password for this device (min 8 characters):');"
        "  if(!pw1) return;"
        "  if(pw1.length < 8){ alert('Password must be at least 8 characters.'); return; }"
        "  if(!/^[\\x20-\\x7e]+$/.test(pw1) || pw1 !== pw1.trim()){ alert('Use printable ASCII characters only, with no leading or trailing spaces - the password is sent as an HTTP header, which cannot carry other characters.'); return; }"
        "  if(pw1 !== await askPassword('Confirm the admin password:')){ alert('Passwords did not match.'); return; }"
        "  try{"
        "    const r = await fetch('/admin/set-password', {method:'POST', body:pw1});"
        "    if(!r.ok) throw new Error(await r.text());"
        "    setAdminToken(pw1);"
        "    alert('Admin password set. Keep it safe - there is no way to recover or reset it short of erasing the device.');"
        "    refresh();"
        "  }catch(e){ alert('Failed to set password: ' + e.message); }"
        "}"
        "async function changePassword(){"
        "  const oldPassword=await askPassword('Enter the current admin password:');"
        "  if(!oldPassword) return;"
        "  const password=await askPassword('New admin password (8-64 printable ASCII characters):');"
        "  if(password===null) return;"
        "  if(password.length<8 || password.length>64 || !/^[\\x20-\\x7e]+$/.test(password) || password!==password.trim()){alert('Use 8-64 printable ASCII characters, without leading or trailing spaces.');return;}"
        "  if(password!==await askPassword('Confirm the new password:')){alert('Passwords did not match.');return;}"
        "  try{"
        "    const r=await fetch('/admin/change-password',{method:'POST',headers:{'X-GDO-Token':oldPassword},body:password});"
        "    if(!r.ok) throw new Error(await r.text());"
        "    setAdminToken(password);"
        "    alert('Admin password changed. Other browser sessions must enter the new password.');"
        "  }catch(e){alert('Password change failed: '+e.message);}"
        "}"
        "function renderOtaReview(s){"
        "  document.getElementById('fwRollbackButton').disabled=!s.ota_rollback_eligible;"
        "  document.getElementById('fwRollbackStatus').textContent=s.ota_rollback_eligible?'Available: '+s.other_fw_version:'Unavailable: other slot is empty, unconfirmed, or has unknown settings compatibility.';"
        "  document.getElementById('fwConfirmRow').style.display=s.ota_pending?'flex':'none';"
        "  if(s.ota_pending){"
        "    document.getElementById('fwUploadRow').style.display='none';"
        "    document.getElementById('fwStatus').textContent='Validated: '+s.ota_pending_version+' on '+s.ota_pending_partition+'. Confirm within '+Math.ceil(s.ota_confirm_remaining_ms/1000)+' seconds, or cancel.';"
        "  }else if(document.getElementById('fwStatus').textContent.startsWith('Validated:')){"
        "    document.getElementById('fwUploadRow').style.display='flex';"
        "    document.getElementById('fwStatus').textContent='Review expired or cancelled. Upload again to continue.';"
        "  }"
        "}"
        "async function loadActivity(){"
        "  try{"
        "    const headers=await authHeaders(); if(!adminToken) return;"
        "    const r=await fetch('/activity',{headers});"
        "    if(!r.ok){if(r.status===401) setAdminToken('');throw new Error(await r.text());}"
        "    const entries=await r.json();"
        "    document.getElementById('activity').textContent=entries.map(e=>(e.unix_time>0?new Date(e.unix_time*1000).toLocaleString():'Uptime '+Math.floor(e.uptime_ms/1000)+'s')+' · '+e.source+': '+e.message).join('\\n') || 'No recent activity.';"
        "  }catch(e){document.getElementById('activity').textContent='Activity unavailable: '+e.message;}"
        "}"
        "function pill(el, text, cls){ el.textContent = text; el.className = 'pill ' + cls; }"
        "function doorCls(s){ if(s==='Closed') return 'good'; if(s==='Open') return 'neutral'; if(s==='Opening'||s==='Closing') return 'warn'; if(s==='Stopped') return 'bad'; return 'off'; }"
        "function lightCls(s){ return s==='On' ? 'warn' : 'off'; }"
        "function lockCls(s){ if(s==='Locked') return 'good'; if(s==='Unlocked') return 'neutral'; return 'off'; }"
        "function motionCls(s){ return s==='Detected' ? 'neutral' : 'off'; }"
        "function obstructionCls(s){ if(s==='Clear') return 'good'; if(s==='Obstructed') return 'bad'; return 'off'; }"
        "function batteryCls(s){ if(s==='Full') return 'good'; if(s==='Charging') return 'neutral'; return 'off'; }"
        "function fmtUptime(s){"
        "  s = Math.max(0, Math.floor(s));"
        "  const d = Math.floor(s/86400), h = Math.floor((s%86400)/3600), m = Math.floor((s%3600)/60);"
        "  if (d > 0) return 'up ' + d + 'd ' + h + 'h';"
        "  if (h > 0) return 'up ' + h + 'h ' + m + 'm';"
        "  return 'up ' + m + 'm';"
        "}"
        "function safeLogFilename(name){"
        "  const base = (name || 'gdo').toLowerCase().replace(/[^a-z0-9]+/g, '-').replace(/^-+|-+$/g, '');"
        "  return (base || 'gdo') + '-log.txt';"
        "}"
        "function logLineLevel(line){"
        "  if(/^E \\(/.test(line)) return 'err';"
        "  if(/^W \\(/.test(line)) return 'warn';"
        "  if(/^I \\(/.test(line)) return 'info';"
        "  if(/^[DV] \\(/.test(line)) return 'dbg';"
        "  return 'other';"
        "}"
        "function filterLogLines(raw, query, level){"
        "  const q = (query || '').trim().toLowerCase();"
        "  const lines = (raw || '').split('\\n');"
        "  const out = [];"
        "  for(let i = 0; i < lines.length; i++){"
        "    const l = lines[i];"
        "    const lv = logLineLevel(l);"
        "    if(level === 'err' && lv !== 'err') continue;"
        "    if(level === 'warn' && lv !== 'err' && lv !== 'warn') continue;"
        "    if(level === 'info' && lv === 'dbg') continue;"
        "    if(q && l.toLowerCase().indexOf(q) === -1) continue;"
        "    out.push(l);"
        "  }"
        "  return out;"
        "}"
        "let rawLogText = '';"
        "function renderLogView(){"
        "  const pre = document.getElementById('log');"
        "  const q = document.getElementById('logSearch').value || '';"
        "  const lv = document.getElementById('logLevel').value || 'all';"
        "  const lines = filterLogLines(rawLogText, q, lv);"
        "  const wasAtBottom = (pre.scrollTop + pre.clientHeight) >= (pre.scrollHeight - 24);"
        "  if(typeof document.createDocumentFragment === 'function' && typeof pre.replaceChildren === 'function'){"
        "    const frag = document.createDocumentFragment();"
        "    for(let i = 0; i < lines.length; i++){"
        "      const sp = document.createElement('span');"
        "      const cl = logLineLevel(lines[i]);"
        "      if(cl !== 'other') sp.className = 'l-' + cl;"
        "      sp.textContent = lines[i] + (i + 1 < lines.length ? '\\n' : '');"
        "      frag.appendChild(sp);"
        "    }"
        "    pre.replaceChildren(frag);"
        "  } else {"
        "    pre.textContent = lines.join('\\n');"
        "  }"
        "  const info = document.getElementById('loginfo');"
        "  if(q || lv !== 'all') info.textContent = '(' + lines.length + ' matching lines · ' + rawLogText.length + ' B)';"
        "  else info.textContent = '(' + rawLogText.length + ' bytes)';"
        "  if(wasAtBottom) pre.scrollTop = pre.scrollHeight;"
        "}"
        "async function copyLogs(){"
        "  const btn = document.getElementById('btnCopyLog');"
        "  const q = document.getElementById('logSearch').value || '';"
        "  const lv = document.getElementById('logLevel').value || 'all';"
        "  const text = rawLogText ? filterLogLines(rawLogText, q, lv).join('\\n') : (document.getElementById('log').textContent || '');"
        "  try{"
        "    if(typeof navigator !== 'undefined' && navigator.clipboard && navigator.clipboard.writeText){"
        "      await navigator.clipboard.writeText(text);"
        "    } else {"
        "      const ta = document.createElement('textarea'); ta.value = text; document.body.appendChild(ta); ta.select(); document.execCommand('copy'); ta.remove();"
        "    }"
        "    btn.textContent = 'Copied!'; setTimeout(()=>{ btn.textContent = 'Copy'; }, 1800);"
        "  }catch(e){ btn.textContent = 'Copy failed'; setTimeout(()=>{ btn.textContent = 'Copy'; }, 1800); }"
        "}"
        "let lastStatus = null;"
        "let devNameLoaded = false;"
        "let reconnecting = false;"
        "let reconnectStartMs = 0;"
        "let preRebootUptime = null;"
        "function startReconnectWatch(msg){"
        "  reconnecting = true;"
        "  reconnectStartMs = Date.now();"
        "  preRebootUptime = (lastStatus && typeof lastStatus.uptime_s === 'number') ? lastStatus.uptime_s : null;"
        "  document.getElementById('auto').checked = false;"
        "  document.getElementById('reconnectBanner').style.display = 'block';"
        "  document.getElementById('reconnectMsg').textContent = msg || 'Rebooting... waiting for device to come back online.';"
        "  pill(document.getElementById('connPill'), 'Rebooting', 'warn');"
        "  setTimeout(pollReconnect, 2500);"
        "}"
        "async function pollReconnect(){"
        "  if(!reconnecting) return;"
        "  const elapsed = Math.round((Date.now() - reconnectStartMs) / 1000);"
        "  document.getElementById('reconnectMsg').textContent = 'Waiting for device to come back online... (' + elapsed + 's)';"
        "  try{"
        "    const r = await fetch('/status');"
        "    if(r.ok){"
        "      const s = await r.json();"
        "      const booted = (preRebootUptime === null) || (typeof s.uptime_s === 'number' && s.uptime_s < preRebootUptime) || elapsed >= 6;"
        "      if(booted){"
        "        reconnecting = false;"
        "        document.getElementById('reconnectBanner').style.display = 'none';"
        "        document.getElementById('auto').checked = true;"
        "        document.getElementById('fwUploadRow').style.display = 'flex';"
        "        document.getElementById('fwProgressWrap').style.display = 'none';"
        "        document.getElementById('fwConfirmRow').style.display = 'none';"
        "        document.getElementById('fwStatus').textContent = 'Device reconnected.';"
        "        acLoaded = false; scLoaded = false; devNameLoaded = false;"
        "        refresh(false);"
        "        scanPeers(false);"
        "        return;"
        "      }"
        "    }"
        "  }catch(e){}"
        "  if(elapsed < 90) setTimeout(pollReconnect, 1500);"
        "  else { reconnecting = false; document.getElementById('reconnectMsg').textContent = 'Device has not responded after 90s - reload when ready.'; }"
        "}"
        "async function restartDevice(){"
        "  if(!confirm('Restart the device now? HomeKit and the door link will be briefly unavailable.')) return;"
        "  try{"
        "    const headers = await authHeaders(); if(!adminToken) return;"
        "    const r = await fetch('/restart', {method:'POST',headers});"
        "    if(!r.ok){ if(r.status===401) setAdminToken(''); throw new Error(await r.text()); }"
        "    document.getElementById('log').textContent = 'Restarting... waiting for device to reconnect.';"
        "    startReconnectWatch('Restarting... waiting for device to come back online.');"
        "  }catch(e){"
        "    document.getElementById('log').textContent = 'Restart failed: ' + e.message;"
        "  }"
        "}"
        "async function downloadLogs(){"
        "  try{"
        "    const headers = await authHeaders(); if(!adminToken) return;"
        "    const r = await fetch('/logs/download', {headers});"
        "    if(!r.ok){ if(r.status===401) setAdminToken(''); throw new Error(await r.text()); }"
        "    const url = URL.createObjectURL(await r.blob());"
        "    const a = document.createElement('a'); a.href=url; a.download=safeLogFilename(lastStatus && lastStatus.device_name);"
        "    document.body.appendChild(a); a.click(); a.remove();"
        "    setTimeout(()=>URL.revokeObjectURL(url), 1000);"
        "  }catch(e){ document.getElementById('log').textContent = 'Log download failed: ' + e.message; }"
        "}"
        "function focusDeviceName(){"
        "  const inp = document.getElementById('devNameInput');"
        "  if(inp){ if(typeof inp.scrollIntoView === 'function') inp.scrollIntoView({behavior:'smooth',block:'center'}); inp.focus(); if(typeof inp.select === 'function') inp.select(); }"
        "}"
        "async function saveDeviceName(valOverride){"
        "  const inp = document.getElementById('devNameInput');"
        "  const st = document.getElementById('devNameStatus');"
        "  const name = (valOverride !== undefined) ? valOverride : (inp.value || '').trim();"
        "  if(name.length > 32){ st.textContent = 'Max 32 characters.'; return; }"
        "  if(name && !/^[\\x20-\\x7e]+$/.test(name)){ st.textContent = 'Printable ASCII characters only.'; return; }"
        "  const headers = await authHeaders(); if(!adminToken) return;"
        "  st.textContent = 'Saving...';"
        "  try{"
        "    const r = await fetch('/settings/device-name', {"
        "      method:'POST',"
        "      headers:{...headers, 'Content-Type':'application/x-www-form-urlencoded'},"
        "      body:'name=' + encodeURIComponent(name)"
        "    });"
        "    if(!r.ok){ if(r.status===401) setAdminToken(''); throw new Error(await r.text()); }"
        "    devNameLoaded = false;"
        "    st.textContent = name ? 'Label saved.' : 'Reset to default.';"
        "    refresh(false);"
        "    setTimeout(()=>{ st.textContent = ''; }, 3000);"
        "  }catch(e){ st.textContent = 'Save failed: ' + e.message; }"
        "}"
        "function clearDeviceName(){ document.getElementById('devNameInput').value = ''; saveDeviceName(''); }"
        "function flashMsg(id, text, ms){"
        "  const el = document.getElementById(id); el.textContent = text;"
        "  if(ms) setTimeout(()=>{ if(el.textContent === text) el.textContent = ''; }, ms);"
        "}"
        "async function controlDoor(){"
        "  if(!lastStatus || !lastStatus.gdo_synced) return;"
        "  const isClosed = (lastStatus.door === 'Closed');"
        "  const action = isClosed ? 'open' : 'close';"
        "  const label = (lastStatus.device_name || 'Garage Door');"
        "  if(!confirm((isClosed ? 'Open ' : 'Close ') + label + ' now?')) return;"
        "  const headers = await authHeaders(); if(!adminToken) return;"
        "  const btn = document.getElementById('btnDoor'); btn.disabled = true;"
        "  flashMsg('msgDoor', isClosed ? 'Opening...' : 'Starting 5s warning...', 0);"
        "  try{"
        "    const r = await fetch('/control/door', {"
        "      method:'POST',"
        "      headers:{...headers, 'Content-Type':'application/x-www-form-urlencoded'},"
        "      body:'action=' + action"
        "    });"
        "    if(!r.ok){ if(r.status===401) setAdminToken(''); throw new Error(await r.text()); }"
        "    flashMsg('msgDoor', isClosed ? 'Open command sent' : 'Closing (5s warning)', 4000);"
        "    setTimeout(()=>refresh(false), 700);"
        "  }catch(e){ flashMsg('msgDoor', e.message, 4500); btn.disabled = false; }"
        "}"
        "async function controlLight(){"
        "  if(!lastStatus || !lastStatus.gdo_synced) return;"
        "  const next = (lastStatus.light === 'On') ? 'off' : 'on';"
        "  const headers = await authHeaders(); if(!adminToken) return;"
        "  const btn = document.getElementById('btnLight'); btn.disabled = true;"
        "  flashMsg('msgLight', 'Sending...', 0);"
        "  try{"
        "    const r = await fetch('/control/light', {"
        "      method:'POST',"
        "      headers:{...headers, 'Content-Type':'application/x-www-form-urlencoded'},"
        "      body:'state=' + next"
        "    });"
        "    if(!r.ok){ if(r.status===401) setAdminToken(''); throw new Error(await r.text()); }"
        "    flashMsg('msgLight', next === 'on' ? 'Turning on...' : 'Turning off...', 3000);"
        "    setTimeout(()=>refresh(false), 800);"
        "  }catch(e){ flashMsg('msgLight', e.message, 4500); btn.disabled = false; }"
        "}"
        "async function controlLock(){"
        "  if(!lastStatus || !lastStatus.gdo_synced) return;"
        "  const next = (lastStatus.lock === 'Locked') ? 'unlock' : 'lock';"
        "  const headers = await authHeaders(); if(!adminToken) return;"
        "  const btn = document.getElementById('btnLock'); btn.disabled = true;"
        "  flashMsg('msgLock', 'Sending...', 0);"
        "  try{"
        "    const r = await fetch('/control/lock', {"
        "      method:'POST',"
        "      headers:{...headers, 'Content-Type':'application/x-www-form-urlencoded'},"
        "      body:'state=' + next"
        "    });"
        "    if(!r.ok){ if(r.status===401) setAdminToken(''); throw new Error(await r.text()); }"
        "    flashMsg('msgLock', next === 'lock' ? 'Locking...' : 'Unlocking...', 3000);"
        "    setTimeout(()=>refresh(false), 800);"
        "  }catch(e){ flashMsg('msgLock', e.message, 4500); btn.disabled = false; }"
        "}"
        "let discoveredPeers = [];"
        "function loadBookmarks(){"
        "  try{ if(typeof localStorage !== 'undefined'){ const a = JSON.parse(localStorage.getItem(BOOKMARK_KEY) || '[]'); return Array.isArray(a) ? a : []; } }catch(e){}"
        "  return [];"
        "}"
        "function saveBookmarks(list){"
        "  try{ if(typeof localStorage !== 'undefined') localStorage.setItem(BOOKMARK_KEY, JSON.stringify(list)); }catch(e){}"
        "}"
        "function sanitizePeerUrl(raw){"
        "  if(!raw) return '';"
        "  let u = raw.trim();"
        "  if(!/^https?:\\/\\//i.test(u)) u = 'http://' + u;"
        "  try{ const parsed = new URL(u); if(parsed.protocol !== 'http:' && parsed.protocol !== 'https:') return ''; return parsed.origin + '/'; }catch(e){ return ''; }"
        "}"
        "function addBookmarkPeer(){"
        "  const name = prompt('Door label (e.g. Double Garage Door):');"
        "  if(!name || !name.trim()) return;"
        "  const rawUrl = prompt('Dashboard URL or IP (e.g. 192.168.20.168:8080 or gdo-blaq-e21ffc.local:8080):');"
        "  const url = sanitizePeerUrl(rawUrl);"
        "  if(!url){ alert('Invalid URL.'); return; }"
        "  const list = loadBookmarks().filter(x => x.url !== url);"
        "  list.push({name: name.trim().slice(0, 32), url});"
        "  saveBookmarks(list);"
        "  renderPeers();"
        "}"
        "function removeBookmarkPeer(url){"
        "  saveBookmarks(loadBookmarks().filter(x => x.url !== url));"
        "  renderPeers();"
        "}"
        "function renderPeers(){"
        "  const pillsEl = document.getElementById('peerPills');"
        "  const listEl = document.getElementById('peerList');"
        "  if(!pillsEl || !listEl || typeof pillsEl.replaceChildren !== 'function') return;"
        "  const selfName = (lastStatus && lastStatus.device_name) || 'This Door';"
        "  const selfPill = document.createElement('span');"
        "  selfPill.className = 'peer active';"
        "  const dot = document.createElement('span'); dot.className = 'dot';"
        "  selfPill.appendChild(dot);"
        "  selfPill.appendChild(document.createTextNode(selfName));"
        "  const pillNodes = [selfPill];"
        "  const listNodes = [];"
        "  const seen = new Set();"
        "  const selfHost = (lastStatus && lastStatus.hostname) ? lastStatus.hostname.toLowerCase() : '';"
        "  const selfIp = (lastStatus && lastStatus.ip_address) ? lastStatus.ip_address : '';"
        "  function addPeer(name, url, meta, removable){"
        "    if(!url || seen.has(url)) return;"
        "    seen.add(url);"
        "    const a = document.createElement('a'); a.className = 'peer'; a.href = url; a.textContent = name + ' \\u2197';"
        "    pillNodes.push(a);"
        "    const row = document.createElement('div'); row.className = 'peeritem';"
        "    const left = document.createElement('div');"
        "    const link = document.createElement('a'); link.href = url; link.textContent = name;"
        "    const sub = document.createElement('div'); sub.className = 'meta mono'; sub.textContent = meta;"
        "    left.appendChild(link); left.appendChild(sub); row.appendChild(left);"
        "    if(removable){"
        "      const del = document.createElement('button'); del.className = 'peeract'; del.textContent = 'Remove';"
        "      del.onclick = ()=>removeBookmarkPeer(url);"
        "      row.appendChild(del);"
        "    }"
        "    listNodes.push(row);"
        "  }"
        "  for(let i = 0; i < discoveredPeers.length; i++){"
        "    const p = discoveredPeers[i];"
        "    if(selfHost && p.hostname && p.hostname.toLowerCase() === selfHost) continue;"
        "    if(selfIp && p.ip && p.ip === selfIp) continue;"
        "    const target = p.ip ? ('http://' + p.ip + ':' + (p.port || 8080) + '/') : (p.hostname ? ('http://' + p.hostname + ':' + (p.port || 8080) + '/') : '');"
        "    const url = sanitizePeerUrl(target);"
        "    const meta = (p.hostname || '') + (p.ip ? (' · ' + p.ip) : '');"
        "    addPeer(p.name || p.hostname || 'blaQ', url, meta, false);"
        "  }"
        "  const bms = loadBookmarks();"
        "  for(let i = 0; i < bms.length; i++){"
        "    addPeer(bms[i].name, sanitizePeerUrl(bms[i].url), bms[i].url, true);"
        "  }"
        "  pillsEl.replaceChildren(...pillNodes);"
        "  if(listNodes.length === 0){"
        "    const empty = document.createElement('div'); empty.className = 'hint'; empty.style.margin = '0';"
        "    empty.textContent = 'No other blaQ devices found yet. Click Scan LAN or + Bookmark to add one.';"
        "    listEl.replaceChildren(empty);"
        "  } else {"
        "    listEl.replaceChildren(...listNodes);"
        "  }"
        "}"
        "async function scanPeers(manual){"
        "  const st = document.getElementById('peerScanStatus');"
        "  const btn = document.getElementById('btnScanPeers');"
        "  if(st) st.textContent = 'Scanning...';"
        "  if(btn) btn.disabled = true;"
        "  try{"
        "    const r = await fetch('/peers');"
        "    if(r.ok){"
        "      const d = await r.json();"
        "      discoveredPeers = Array.isArray(d.peers) ? d.peers : [];"
        "      renderPeers();"
        "      if(st) st.textContent = discoveredPeers.length ? (discoveredPeers.length + ' found') : (manual ? 'None found' : '');"
        "    }"
        "  }catch(e){ if(st && manual) st.textContent = 'Scan failed'; }"
        "  if(btn) btn.disabled = false;"
        "}"
        "function updateSignalBars(connected, pct){"
        "  const el = document.getElementById('sigBars');"
        "  if(!el || !el.children) return;"
        "  const bars = !connected ? 0 : (pct >= 80 ? 4 : pct >= 55 ? 3 : pct >= 30 ? 2 : 1);"
        "  el.className = 'sig' + (bars <= 1 ? ' low' : bars === 2 ? ' mid' : '');"
        "  for(let i = 0; i < el.children.length; i++) el.children[i].className = i < bars ? 'on' : '';"
        "}"
        "function syncTzDropdown(tzVal){"
        "  const sel = document.getElementById('scTzPreset');"
        "  const customRow = document.getElementById('scTzCustomRow');"
        "  const inp = document.getElementById('scTz');"
        "  inp.value = tzVal || 'UTC0';"
        "  if(!sel || !sel.options) return;"
        "  let matched = false;"
        "  for(let i = 0; i < sel.options.length; i++){"
        "    if(sel.options[i].value === inp.value){ sel.value = inp.value; matched = true; break; }"
        "  }"
        "  if(!matched){ sel.value = '__custom__'; }"
        "  if(customRow) customRow.style.display = matched ? 'none' : 'flex';"
        "}"
        "function onTzPresetChange(){"
        "  const sel = document.getElementById('scTzPreset');"
        "  const customRow = document.getElementById('scTzCustomRow');"
        "  const inp = document.getElementById('scTz');"
        "  if(sel.value === '__custom__'){"
        "    if(customRow) customRow.style.display = 'flex';"
        "    inp.focus();"
        "  } else {"
        "    inp.value = sel.value;"
        "    if(customRow) customRow.style.display = 'none';"
        "  }"
        "}"
        "function updateOverviewControls(s){"
        "  const synced = !!s.gdo_synced;"
        "  const door = s.door || '?';"
        "  const light = s.light || '?';"
        "  const lock = s.lock || '?';"
        "  const tileDoor = document.getElementById('tileDoor');"
        "  const tileLight = document.getElementById('tileLight');"
        "  const tileLock = document.getElementById('tileLock');"
        "  tileDoor.className = 'tile' + (door==='Closed' ? ' closed' : door==='Open' ? ' open' : (door==='Opening'||door==='Closing') ? ' moving' : '');"
        "  tileLight.className = 'tile' + (light==='On' ? ' lit' : '');"
        "  tileLock.className = 'tile' + (lock==='Locked' ? ' locked' : '');"
        "  const slats = document.getElementById('svgDoorSlats');"
        "  if(slats && slats.style) slats.style.opacity = (door === 'Open') ? '0.15' : '1';"
        "  const shackle = document.getElementById('svgLockShackle');"
        "  if(shackle && typeof shackle.setAttribute === 'function'){"
        "    shackle.setAttribute('d', lock === 'Locked' ? 'M8 11V7a4 4 0 0 1 8 0v4' : 'M8 11V7a4 4 0 0 1 7.6-1.7');"
        "  }"
        "  const btnDoor = document.getElementById('btnDoor');"
        "  const moving = (door === 'Opening' || door === 'Closing');"
        "  btnDoor.disabled = !synced || moving || door === 'Unknown';"
        "  btnDoor.textContent = door === 'Closed' ? 'Open Door' : (moving ? door + '...' : 'Close Door');"
        "  btnDoor.className = 'actbtn' + (door === 'Open' || door === 'Stopped' ? ' primary' : '');"
        "  const btnLight = document.getElementById('btnLight');"
        "  btnLight.disabled = !synced || light === 'Unknown';"
        "  btnLight.textContent = light === 'On' ? 'Turn Off' : 'Turn On';"
        "  const btnLock = document.getElementById('btnLock');"
        "  btnLock.disabled = !synced || lock === 'Unknown';"
        "  btnLock.textContent = lock === 'Locked' ? 'Unlock Remotes' : 'Lock Remotes';"
        "}"
        "async function refresh(requestToken=false){"
        "  try{"
        "    const s = await (await fetch('/status')).json();"
        "    lastStatus = s;"
        "    renderOtaReview(s);"
        "    pill(document.getElementById('connPill'), 'Live', 'good live');"
        "    const title = s.device_name || 'GDO blaQ';"
        "    document.getElementById('hdrTitle').textContent = title;"
        "    if(typeof document.title === 'string') document.title = title + ' - GDO blaQ';"
        "    if(!devNameLoaded){ document.getElementById('devNameInput').value = s.custom_name || ''; devNameLoaded = true; }"
        "    renderPeers();"
        "    document.getElementById('pwSetupBanner').style.display = s.password_set ? 'none' : 'block';"
        "    document.getElementById('pairingFaultBanner').style.display = s.pairing_fault ? 'block' : 'none';"
        "    document.getElementById('syncBadge').textContent = s.gdo_synced ? 'Opener synced' : 'Waiting for opener sync...';"
        "    pill(document.getElementById('pillDoor'), s.door || '?', doorCls(s.door));"
        "    pill(document.getElementById('pillLight'), s.light || '?', lightCls(s.light));"
        "    pill(document.getElementById('pillLock'), s.lock || '?', lockCls(s.lock));"
        "    updateOverviewControls(s);"
        "    const isV1 = (s.protocol || '').indexOf('1.0') !== -1;"
        "    pill(document.getElementById('pillMotion'), s.motion || '?', motionCls(s.motion));"
        "    pill(document.getElementById('pillObstruction'), s.obstruction || '?', obstructionCls(s.obstruction));"
        "    pill(document.getElementById('pillBattery'), (isV1 && s.battery === 'Unknown') ? 'N/A (Sec+ 1.0)' : (s.battery || '?'), batteryCls(s.battery));"
        "    document.getElementById('valOpenings').textContent = (isV1 && s.openings === 0) ? 'N/A (Sec+ 1.0)' : ((typeof s.openings === 'number') ? s.openings.toLocaleString() : '?');"
        "    updateSignalBars(!!s.wifi_connected, s.wifi_rssi_pct || 0);"
        "    document.getElementById('valWifi').textContent = s.wifi_connected ? (s.wifi_rssi + ' dBm (' + s.wifi_rssi_pct + '%)') : 'disconnected';"
        "    document.getElementById('valHeap').textContent = (typeof s.free_heap === 'number') ? (s.free_heap.toLocaleString() + ' B (min ' + (s.min_free_heap || 0).toLocaleString() + ')') : '?';"
        "    document.getElementById('valHap').textContent = (typeof s.hap_sessions === 'number') ? s.hap_sessions : '?';"
        "    document.getElementById('valReset').textContent = s.last_reset_reason || '?';"
        "    const rxEl = document.getElementById('valRxErr');"
        "    rxEl.textContent = (typeof s.rx_error_count === 'number') ? s.rx_error_count : '?';"
        "    rxEl.className = 'value mono' + ((s.rx_error_count || 0) > 0 ? ' warn' : '');"
        "    document.getElementById('valIp').textContent = s.ip_address || '?';"
        "    document.getElementById('valDevId').textContent = s.device_id ? ('(' + s.device_id + ')') : '';"
        "    const hostLink = document.getElementById('hdrHostLink');"
        "    if(s.hostname){ hostLink.textContent = s.hostname + ':8080'; hostLink.href = 'http://' + s.hostname + ':8080/'; }"
        "    document.getElementById('hdrProtocol').textContent = (s.protocol || '?') + (s.gdo_synced ? '' : ' - not synced');"
        "    if (typeof s.uptime_s === 'number') document.getElementById('hdrUptime').textContent = fmtUptime(s.uptime_s);"
        "    document.getElementById('hdrVersion').textContent = 'fw ' + (s.fw_version || '?') + ' · ' + (s.running_partition || '?');"
        "    if (!acLoaded) {"
        "      document.getElementById('acEnabled').checked = !!s.auto_close_enabled;"
        "      document.getElementById('acMinutes').value = s.auto_close_minutes;"
        "      acLoaded = true;"
        "    }"
        "    if (!pcSaving && typeof s.pre_close_buzzer === 'boolean') document.getElementById('pcBuzzer').checked = s.pre_close_buzzer;"
        "    acRemainingS = (typeof s.auto_close_remaining_s === 'number') ? s.auto_close_remaining_s : null;"
        "    renderCountdown();"
        "    if (!scLoaded) {"
        "      document.getElementById('scEnabled').checked = !!s.close_schedule_enabled;"
        "      document.getElementById('scTime').value = s.close_schedule_time || '23:00';"
        "      syncTzDropdown(s.timezone || 'UTC0');"
        "      let bz = '';"
        "      try { bz = Intl.DateTimeFormat().resolvedOptions().timeZone || ''; } catch(e) {}"
        "      const sug = suggestTimezone(s.timezone || 'UTC0', !!s.close_schedule_enabled, bz);"
        "      if (sug) {"
        "        syncTzDropdown(sug);"
        "        document.getElementById('scStatus').textContent = 'Detected ' + bz + ' - Save to apply.';"
        "      }"
        "      scLoaded = true;"
        "    }"
        "    renderScheduleInfo(s);"
        "    document.getElementById('fwPartition').textContent = s.running_partition || '?';"
        "    document.getElementById('fwVersion').textContent = s.fw_version || '?';"
        "    document.getElementById('fwOtherPartition').textContent = s.other_partition || '?';"
        "    document.getElementById('fwOtherVersion').textContent = s.other_fw_version || '?';"
        "  }catch(e){"
        "    if(!reconnecting) pill(document.getElementById('connPill'), 'Offline', 'bad');"
        "  }"
        "  try{"
        "    if(requestToken) await authHeaders();"
        "    if(!adminToken){ document.getElementById('log').textContent='Click Locked above or Refresh now to enter your admin password and view logs.'; return; }"
        "    const r = await fetch('/logs', {headers:{'X-GDO-Token':adminToken}});"
        "    if(!r.ok){ if(r.status===401) setAdminToken(''); throw new Error(await r.text()); }"
        "    rawLogText = await r.text();"
        "    renderLogView();"
        "  }catch(e){ document.getElementById('log').textContent='Log fetch failed: ' + e.message; }"
        "}"
        "let acLoaded = false;"
        "async function refreshAutoCloseFields(){"
        "  const statusEl = document.getElementById('acStatus');"
        "  statusEl.textContent = 'Refreshing...';"
        "  try{"
        "    const s = await (await fetch('/status')).json();"
        "    document.getElementById('acEnabled').checked = !!s.auto_close_enabled;"
        "    document.getElementById('acMinutes').value = s.auto_close_minutes;"
        "    statusEl.textContent = 'Refreshed.';"
        "    setTimeout(function(){ statusEl.textContent = ''; }, 2000);"
        "  }catch(e){"
        "    statusEl.textContent = 'Refresh failed - check connection.';"
        "  }"
        "}"
        "let acRemainingS = null;"
        "function renderCountdown(){"
        "  const el = document.getElementById('acCountdown');"
        "  if (acRemainingS === null || acRemainingS < 0) { el.textContent = ''; return; }"
        "  const m = Math.floor(acRemainingS / 60);"
        "  const s = acRemainingS % 60;"
        "  el.textContent = 'Auto-closing in ' + m + ':' + String(s).padStart(2, '0');"
        "}"
        "setInterval(function(){"
        "  if (acRemainingS !== null && acRemainingS > 0) {"
        "    acRemainingS--;"
        "    renderCountdown();"
        "  }"
        "}, 1000);"
        "let pcSaving = false;"
        "async function savePreCloseBuzzer(el){"
        "  const enabled = el.checked ? 1 : 0;"
        "  const statusEl = document.getElementById('acStatus');"
        "  pcSaving = true;"
        "  const headers = await authHeaders();"
        "  if(!adminToken){ el.checked = !el.checked; pcSaving = false; return; }"
        "  statusEl.textContent = 'Saving...';"
        "  try{"
        "    const r = await fetch('/settings/pre-close-buzzer', {"
        "      method: 'POST',"
        "      headers: {...headers, 'Content-Type': 'application/x-www-form-urlencoded'},"
        "      body: 'enabled=' + enabled"
        "    });"
        "    if(!r.ok){ if(r.status===401) setAdminToken(''); throw new Error(await r.text()); }"
        "    statusEl.textContent = enabled ? 'Beep on.' : 'Beep muted.';"
        "    setTimeout(function(){ statusEl.textContent = ''; }, 3000);"
        "  }catch(e){"
        "    el.checked = !el.checked;"
        "    statusEl.textContent = 'Save failed: ' + e.message;"
        "  }"
        "  pcSaving = false;"
        "}"
        "async function saveAutoClose(){"
        "  const enabled = document.getElementById('acEnabled').checked ? 1 : 0;"
        "  const minutesRaw = parseInt(document.getElementById('acMinutes').value, 10);"
        "  const minutes = Number.isNaN(minutesRaw) ? 60 : minutesRaw;"
        "  const statusEl = document.getElementById('acStatus');"
        "  const headers = await authHeaders(); if(!adminToken) return;"
        "  statusEl.textContent = 'Saving...';"
        "  try{"
        "    const r = await fetch('/settings/auto-close', {"
        "      method: 'POST',"
        "      headers: {...headers, 'Content-Type': 'application/x-www-form-urlencoded'},"
        "      body: 'enabled=' + enabled + '&minutes=' + minutes"
        "    });"
        "    if(!r.ok){ if(r.status===401) setAdminToken(''); throw new Error(await r.text()); }"
        "    statusEl.textContent = 'Saved.';"
        "    refresh();"
        "    setTimeout(function(){ statusEl.textContent = ''; }, 3000);"
        "  }catch(e){"
        "    statusEl.textContent = 'Save failed: ' + e.message;"
        "  }"
        "}"
        "let scLoaded = false;"
        "const TZ_MAP = {"
        "  'America/New_York':'EST5EDT,M3.2.0,M11.1.0','America/Chicago':'CST6CDT,M3.2.0,M11.1.0',"
        "  'America/Denver':'MST7MDT,M3.2.0,M11.1.0','America/Phoenix':'MST7',"
        "  'America/Los_Angeles':'PST8PDT,M3.2.0,M11.1.0','America/Anchorage':'AKST9AKDT,M3.2.0,M11.1.0',"
        "  'Pacific/Honolulu':'HST10','America/Toronto':'EST5EDT,M3.2.0,M11.1.0',"
        "  'America/Vancouver':'PST8PDT,M3.2.0,M11.1.0','Europe/London':'GMT0BST,M3.5.0/1,M10.5.0',"
        "  'Europe/Dublin':'IST-1GMT0,M10.5.0,M3.5.0/1','Europe/Paris':'CET-1CEST,M3.5.0,M10.5.0/3',"
        "  'Europe/Berlin':'CET-1CEST,M3.5.0,M10.5.0/3','Europe/Madrid':'CET-1CEST,M3.5.0,M10.5.0/3',"
        "  'Europe/Rome':'CET-1CEST,M3.5.0,M10.5.0/3','Europe/Amsterdam':'CET-1CEST,M3.5.0,M10.5.0/3',"
        "  'Europe/Athens':'EET-2EEST,M3.5.0/3,M10.5.0/4','Australia/Sydney':'AEST-10AEDT,M10.1.0,M4.1.0/3',"
        "  'Australia/Perth':'AWST-8','Pacific/Auckland':'NZST-12NZDT,M9.5.0,M4.1.0/3','UTC':'UTC0'"
        "};"
        "function suggestTimezone(deviceTz, scheduleEnabled, browserZone){"
        "  const m = TZ_MAP[browserZone];"
        "  return (!scheduleEnabled && deviceTz === 'UTC0' && m && m !== 'UTC0') ? m : '';"
        "}"
        "function useBrowserTz(){"
        "  const st = document.getElementById('scStatus');"
        "  let name = '';"
        "  try { name = Intl.DateTimeFormat().resolvedOptions().timeZone || ''; } catch(e) {}"
        "  if (TZ_MAP[name]) { syncTzDropdown(TZ_MAP[name]); st.textContent = 'Using ' + name + '. Save to apply.'; }"
        "  else { st.textContent = 'Unknown zone' + (name ? ' (' + name + ')' : '') + ' - choose Custom POSIX TZ.'; }"
        "}"
        "function renderScheduleInfo(s){"
        "  const el = document.getElementById('scInfo');"
        "  if (!s) { el.textContent = ''; return; }"
        "  if (!s.clock_synced) { el.textContent = 'Clock not synced yet - the schedule will not run until it is.'; return; }"
        "  el.textContent = s.close_schedule_enabled"
        "    ? ('Closes at ' + s.close_schedule_time + ' device time (timezone ' + s.timezone + '). Device time now: ' + s.local_time + '. Check this matches your clock.')"
        "    : ('Device local time: ' + s.local_time + ' (timezone ' + s.timezone + ')');"
        "}"
        "async function saveSchedule(){"
        "  const enabled = document.getElementById('scEnabled').checked ? 1 : 0;"
        "  const time = document.getElementById('scTime').value;"
        "  const tz = document.getElementById('scTz').value.trim();"
        "  const statusEl = document.getElementById('scStatus');"
        "  const headers = await authHeaders(); if(!adminToken) return;"
        "  statusEl.textContent = 'Saving...';"
        "  try{"
        "    const r = await fetch('/settings/close-schedule', {"
        "      method: 'POST',"
        "      headers: {...headers, 'Content-Type': 'application/x-www-form-urlencoded'},"
        "      body: 'enabled=' + enabled + '&time=' + encodeURIComponent(time) + '&tz=' + encodeURIComponent(tz)"
        "    });"
        "    if(!r.ok){ if(r.status===401) setAdminToken(''); throw new Error(await r.text()); }"
        "    statusEl.textContent = 'Saved.';"
        "    refresh();"
        "    setTimeout(function(){ statusEl.textContent = ''; }, 3000);"
        "  }catch(e){"
        "    statusEl.textContent = 'Save failed: ' + e.message;"
        "  }"
        "}"
        "async function uploadFirmware(){"
        "  const fileInput = document.getElementById('fwFile');"
        "  const statusEl = document.getElementById('fwStatus');"
        "  const wrap = document.getElementById('fwProgressWrap');"
        "  const bar = document.getElementById('fwProgressBar');"
        "  const file = fileInput.files[0];"
        "  if(!file){ statusEl.textContent = 'Choose a .bin file first.'; return; }"
        "  const headers = await authHeaders(); if(!adminToken) return;"
        "  const xhr = new XMLHttpRequest();"
        "  xhr.open('POST', '/firmware/update');"
        "  document.getElementById('fwUploadRow').style.display = 'none';"
        "  wrap.style.display = 'block';"
        "  bar.style.width = '0%';"
        "  statusEl.textContent = 'Uploading...';"
        "  xhr.upload.onprogress = function(e){"
        "    if(e.lengthComputable){"
        "      const pct = Math.round((e.loaded / e.total) * 100);"
        "      bar.style.width = pct + '%';"
        "      statusEl.textContent = 'Uploading... ' + pct + '%';"
        "    }"
        "  };"
        "  xhr.onload = function(){"
        "    if(xhr.status === 200){"
        "      let info = {};"
        "      try{ info = JSON.parse(xhr.responseText); }catch(e){}"
        "      statusEl.textContent = 'Validated: version ' + (info.version || '?')"
        "        + ' on partition ' + (info.partition || '?') + '. Review before rebooting.';"
        "      document.getElementById('fwConfirmRow').style.display = 'flex';"
        "    }else{"
        "      if(xhr.status===401) setAdminToken('');"
        "      statusEl.textContent = 'Upload failed (' + xhr.status + '): ' + xhr.responseText;"
        "      document.getElementById('fwUploadRow').style.display = 'flex';"
        "      wrap.style.display = 'none';"
        "    }"
        "  };"
        "  xhr.onerror = function(){"
        "    statusEl.textContent = 'Upload failed - check connection.';"
        "    document.getElementById('fwUploadRow').style.display = 'flex';"
        "    wrap.style.display = 'none';"
        "  };"
        "  xhr.setRequestHeader('X-GDO-Token', headers['X-GDO-Token']);"
        "  xhr.send(file);"
        "}"
        "async function confirmFirmware(){"
        "  const statusEl = document.getElementById('fwStatus');"
        "  if(!confirm('Reboot into the uploaded firmware now? HomeKit and the door link will be briefly unavailable.')) return;"
        "  const headers = await authHeaders(); if(!adminToken) return;"
        "  document.getElementById('fwConfirmRow').style.display = 'none';"
        "  try{"
        "    const r = await fetch('/firmware/confirm', {method:'POST',headers});"
        "    if(!r.ok){ if(r.status===401) setAdminToken(''); throw new Error(await r.text()); }"
        "    statusEl.textContent = 'Rebooting into new firmware...';"
        "    startReconnectWatch('Rebooting into new firmware... waiting for device to reconnect.');"
        "  }catch(e){"
        "    statusEl.textContent = 'Confirm failed: ' + e.message; document.getElementById('fwConfirmRow').style.display = 'flex';"
        "  }"
        "}"
        "async function cancelFirmware(){"
        "  const statusEl = document.getElementById('fwStatus');"
        "  const headers = await authHeaders(); if(!adminToken) return;"
        "  try{ const r=await fetch('/firmware/cancel', {method:'POST',headers}); if(!r.ok){if(r.status===401) setAdminToken(''); throw new Error(await r.text());} }catch(e){statusEl.textContent='Cancel failed: '+e.message; return;}"
        "  document.getElementById('fwConfirmRow').style.display = 'none';"
        "  document.getElementById('fwUploadRow').style.display = 'flex';"
        "  document.getElementById('fwProgressWrap').style.display = 'none';"
        "  statusEl.textContent = 'Cancelled - upload was not applied.';"
        "}"
        "async function rollbackFirmware(){"
        "  const statusEl = document.getElementById('fwRollbackStatus');"
        "  const other = document.getElementById('fwOtherPartition').textContent;"
        "  const otherVer = document.getElementById('fwOtherVersion').textContent;"
        "  if(otherVer === 'none' || otherVer === '?'){ statusEl.textContent = 'No valid image on the other slot.'; return; }"
        "  if(!confirm('Roll back to ' + other + ' (' + otherVer + ') and reboot now? HomeKit and the door link will be briefly unavailable.')) return;"
        "  const headers = await authHeaders(); if(!adminToken) return;"
        "  try{"
        "    const r = await fetch('/firmware/rollback', {method:'POST',headers});"
        "    if(r.ok){"
        "      statusEl.textContent = 'Rolling back and rebooting...';"
        "      startReconnectWatch('Rolling back firmware... waiting for device to reconnect.');"
        "    }else{"
        "      if(r.status===401) setAdminToken('');"
        "      statusEl.textContent = 'Rollback failed (' + r.status + '): ' + await r.text();"
        "    }"
        "  }catch(e){"
        "    statusEl.textContent = 'Rollback failed - check connection.';"
        "  }"
        "}"
        "refresh();"
        "setInterval(function(){ if(document.getElementById('auto').checked) refresh(); }, 3000);"
        "</script>"
        "</body></html>";

    httpd_resp_set_type(req, "text/html");
    return httpd_resp_send(req, page, HTTPD_RESP_USE_STRLEN);
}

// gdolib's *_to_string() functions are outside this codebase - if any of
// them return NULL for an enum value they don't have a case for (e.g. an
// uninitialized/default-zero protocol value before sync ever completes),
// passing that straight into a %s format crashes with a NULL-pointer read.
// Confirmed via a real crash backtrace landing inside snprintf() in
// status_get_handler(). Wrap every such call so a NULL is survivable.
static inline const char *safe_str(const char *s)
{
    return s ? s : "null";
}

static esp_err_t status_get_handler(httpd_req_t *req)
{
    gdo_door_state_t door;
    gdo_light_state_t light;
    gdo_lock_state_t lock;
    gdo_obstruction_state_t obstruction;
    gdo_motion_state_t motion;
    gdo_diag_get_last_states(&door, &light, &lock, &obstruction, &motion);

    // Pulled fresh rather than added to gdo_diag_get_last_states() - the
    // detected protocol has turned out to be non-deterministic across
    // boots on some Sec+2.0 hardware (gdolib's own auto-detection can
    // settle on the wrong protocol), so this is worth surfacing directly
    // rather than only being visible by reading a full serial log.
    gdo_status_t full_status = {};
    if (gdo_get_status(&full_status) != ESP_OK) {
        full_status.battery = GDO_BATT_STATE_UNKNOWN;
    }

    wifi_ap_record_t ap_info;
    bool wifi_ok = (esp_wifi_sta_get_ap_info(&ap_info) == ESP_OK);
    int rssi = wifi_ok ? ap_info.rssi : 0;
    // Rough dBm->percentage mapping (-100dBm..-50dBm -> 0%..100%) - purely
    // a friendlier at-a-glance number for the dashboard, not a precision
    // metric; the raw dBm value above is still reported too.
    int rssi_pct = wifi_ok ? (rssi <= -100 ? 0 : rssi >= -50 ? 100 : (rssi + 100) * 2) : 0;

    char ip_str[16] = "unknown";
    esp_netif_t *sta_netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    esp_netif_ip_info_t ip_info;
    if (sta_netif && esp_netif_get_ip_info(sta_netif, &ip_info) == ESP_OK && ip_info.ip.addr != 0) {
        snprintf(ip_str, sizeof(ip_str), IPSTR, IP2STR(&ip_info.ip));
    }

    // -1 ms / 1000 truncates to 0 in C, not -1 - compute explicitly so the
    // "not counting down" sentinel survives the ms->s conversion intact.
    int64_t auto_close_remaining_ms = gdo_get_auto_close_remaining_ms();
    long long auto_close_remaining_s = (auto_close_remaining_ms < 0)
                                            ? -1
                                            : (long long)(auto_close_remaining_ms / 1000);

    const esp_partition_t *running_partition = esp_ota_get_running_partition();
    const esp_app_desc_t *app_desc = esp_app_get_description();

    // The other OTA slot only has a meaningful version once something has
    // actually been written there (e.g. a prior update) - esp_ota_get_
    // partition_description() fails cleanly on a blank/never-written
    // partition, which just means "nothing to roll back to yet".
    const esp_partition_t *other_partition = esp_ota_get_next_update_partition(NULL);
    esp_app_desc_t other_app_desc = {};
    bool have_other_version = other_partition &&
        (esp_ota_get_partition_description(other_partition, &other_app_desc) == ESP_OK);

    gdo_close_schedule_t sched;
    gdo_get_close_schedule(&sched);
    char local_time[24];
    clock_sync_format_local(local_time, sizeof(local_time));

    int64_t now_us = esp_timer_get_time();
    int64_t pending_ms = s_ota_pending_partition ? OTA_CONFIRM_EXPIRY_MS - (now_us / 1000 - s_ota_pending_since_ms) : 0;
    if (pending_ms <= 0) { ota_clear_pending(); pending_ms = 0; }
    char running_version_json[200], other_version_json[200], pending_version_json[200];
    escape_json_version(app_desc ? app_desc->version : "unknown", running_version_json, sizeof(running_version_json));
    escape_json_version(have_other_version ? other_app_desc.version : "none", other_version_json, sizeof(other_version_json));
    escape_json_version(s_ota_pending_version, pending_version_json, sizeof(pending_version_json));

    char display_name[48];
    format_display_name(display_name, sizeof(display_name));
    char dev_name_esc[96], custom_name_esc[96], host_esc[80];
    json_escape_copy(display_name, sizeof(display_name), dev_name_esc, sizeof(dev_name_esc));
    json_escape_copy(s_device_name, sizeof(s_device_name), custom_name_esc, sizeof(custom_name_esc));
    json_escape_copy(s_mdns_host, sizeof(s_mdns_host), host_esc, sizeof(host_esc));

    char buf[3072];
    int n = snprintf(buf, sizeof(buf),
        "{"
        "\"device_name\":\"%s\","
        "\"custom_name\":\"%s\","
        "\"device_id\":\"%s\","
        "\"hostname\":\"%s.local\","
        "\"door\":\"%s\","
        "\"light\":\"%s\","
        "\"lock\":\"%s\","
        "\"obstruction\":\"%s\","
        "\"motion\":\"%s\","
        "\"protocol\":\"%s\","
        "\"gdo_synced\":%s,"
        "\"uptime_s\":%lld,"
        "\"free_heap\":%u,"
        "\"min_free_heap\":%u,"
        "\"wifi_rssi\":%d,"
        "\"wifi_rssi_pct\":%d,"
        "\"wifi_connected\":%s,"
        "\"ip_address\":\"%s\","
        "\"hap_sessions\":%d,"
        "\"last_reset_reason\":\"%s\","
        "\"log_buffer_used\":%u,"
        "\"log_buffer_capacity\":%u,"
        "\"auto_close_enabled\":%s,"
        "\"auto_close_minutes\":%u,"
        "\"pre_close_buzzer\":%s,"
        "\"auto_close_remaining_s\":%lld,"
        "\"close_schedule_enabled\":%s,"
        "\"close_schedule_time\":\"%02u:%02u\","
        "\"timezone\":\"%s\","
        "\"clock_synced\":%s,"
        "\"local_time\":\"%s\","
        "\"rx_error_count\":%u,"
        "\"long_obstruction_count\":%u,"
        "\"openings\":%u,"
        "\"battery\":\"%s\","
        "\"running_partition\":\"%s\","
        "\"fw_version\":\"%s\","
        "\"other_partition\":\"%s\","
        "\"other_fw_version\":\"%s\","
        "\"ota_pending\":%s,\"ota_pending_version\":\"%s\",\"ota_pending_partition\":\"%s\","
        "\"ota_confirm_remaining_ms\":%lld,\"ota_rollback_eligible\":%s,"
        "\"password_set\":%s,"
        "\"pairing_fault\":%s"
        "}",
        dev_name_esc,
        custom_name_esc,
        s_device_id,
        host_esc,
        safe_str(gdo_door_state_to_string(door)),
        safe_str(gdo_light_state_to_string(light)),
        safe_str(gdo_lock_state_to_string(lock)),
        safe_str(gdo_obstruction_state_to_string(obstruction)),
        safe_str(gdo_motion_state_to_string(motion)),
        safe_str(gdo_protocol_type_to_string(full_status.protocol)),
        full_status.synced ? "true" : "false",
        (long long)(esp_timer_get_time() / 1000000),
        (unsigned)esp_get_free_heap_size(),
        (unsigned)esp_get_minimum_free_heap_size(),
        rssi,
        rssi_pct,
        wifi_ok ? "true" : "false",
        ip_str,
        homekit_get_connected_session_count(),
        safe_str(reset_reason_to_string(esp_reset_reason())),
        (unsigned)log_ring_buffer_used(),
        (unsigned)log_ring_buffer_capacity(),
        gdo_get_auto_close_enabled() ? "true" : "false",
        (unsigned)(gdo_get_auto_close_timeout_ms() / 60000),
        gdo_get_pre_close_buzzer() ? "true" : "false",
        auto_close_remaining_s,
        sched.enabled ? "true" : "false",
        (unsigned)(sched.minute / 60), (unsigned)(sched.minute % 60),
        sched.tz,
        clock_sync_is_synced() ? "true" : "false",
        local_time,
        (unsigned)diag_rx_error_count_peek(),
        (unsigned)diag_long_obstruction_count(),
        (unsigned)full_status.openings,
        safe_str(gdo_battery_state_to_string(full_status.battery)),
        running_partition ? running_partition->label : "unknown",
        running_version_json,
        have_other_version ? other_partition->label : "none",
        other_version_json,
        s_ota_pending_partition ? "true" : "false", pending_version_json,
        s_ota_pending_partition ? s_ota_pending_partition->label : "", (long long)pending_ms,
        have_other_version && ota_slot_eligible(other_partition) ? "true" : "false",
        s_admin_password_set ? "true" : "false",
        gdo_diag_get_pairing_fault() ? "true" : "false");

    httpd_resp_set_type(req, "application/json");
    if (n > 0 && (size_t)n < sizeof(buf)) {
        return httpd_resp_send(req, buf, n);
    }
    return httpd_resp_send(req, "{}", 2);
}

static esp_err_t activity_get_handler(httpd_req_t *req)
{
    if (!authorize_mutation(req)) return ESP_FAIL;
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    activity_entry_t *entries = (activity_entry_t *)calloc(32, sizeof(activity_entry_t));
    cJSON *root = cJSON_CreateArray();
    if (!entries || !root) { free(entries); cJSON_Delete(root); httpd_resp_send_500(req); return ESP_FAIL; }
    size_t count = activity_read(entries, 32);
    for (size_t i = 0; i < count; ++i) {
        cJSON *entry = cJSON_CreateObject();
        if (!entry ||
            !cJSON_AddNumberToObject(entry, "id", entries[i].id) ||
            !cJSON_AddNumberToObject(entry, "uptime_ms", entries[i].uptime_ms) ||
            !cJSON_AddNumberToObject(entry, "unix_time", entries[i].unix_time) ||
            !cJSON_AddStringToObject(entry, "source", entries[i].source) ||
            !cJSON_AddStringToObject(entry, "message", entries[i].message) ||
            !cJSON_AddItemToArray(root, entry)) {
            cJSON_Delete(entry);
            cJSON_Delete(root);
            free(entries);
            httpd_resp_send_500(req);
            return ESP_FAIL;
        }
    }
    free(entries);
    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!json) { httpd_resp_send_500(req); return ESP_FAIL; }
    httpd_resp_set_type(req, "application/json");
    esp_err_t result = httpd_resp_send(req, json, HTTPD_RESP_USE_STRLEN);
    free(json);
    return result;
}

// Shared by the inline log view and the download route - only the response
// headers differ (Content-Disposition on the download variant).
static esp_err_t send_log_buffer(httpd_req_t *req, bool as_attachment)
{
    if (!authorize_mutation(req)) return ESP_FAIL;
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    size_t capacity = log_ring_buffer_capacity();
    if (capacity == 0 || !s_log_scratch || !s_log_scratch_mutex) {
        httpd_resp_set_type(req, "text/plain");
        return httpd_resp_send(req, "Log buffer not initialized.", HTTPD_RESP_USE_STRLEN);
    }

    if (xSemaphoreTake(s_log_scratch_mutex, pdMS_TO_TICKS(1000)) != pdTRUE) {
        ESP_LOGW(TAG, "Timed out waiting for log scratch buffer (concurrent request?)");
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }

    size_t n = log_ring_buffer_read(s_log_scratch, capacity);

    httpd_resp_set_type(req, "text/plain");
    if (as_attachment) {
        httpd_resp_set_hdr(req, "Content-Disposition", "attachment; filename=\"gdo-log.txt\"");
    }
    esp_err_t err = httpd_resp_send(req, s_log_scratch, n);

    xSemaphoreGive(s_log_scratch_mutex);
    return err;
}

static esp_err_t logs_get_handler(httpd_req_t *req)
{
    return send_log_buffer(req, false);
}

static esp_err_t logs_download_get_handler(httpd_req_t *req)
{
    return send_log_buffer(req, true);
}

static bool start_httpd_server(void)
{
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.server_port = DIAG_WEB_PORT;
    config.max_uri_handlers = 24;
    config.lru_purge_enable = true;
    // Flash-write paths in the firmware upload handler want more headroom
    // than the 4KB default, and a ~1.7MB upload over a slow WiFi link
    // shouldn't time out mid-chunk on the default 5s recv timeout.
    config.stack_size = 8192;
    config.recv_wait_timeout = 15;

    if (httpd_start(&s_server, &config) != ESP_OK) {
        ESP_LOGE(TAG, "Failed to start diagnostics web server on port %d", DIAG_WEB_PORT);
        s_server = nullptr;
        return false;
    }

    httpd_uri_t root_uri = {};
    root_uri.uri = "/";
    root_uri.method = HTTP_GET;
    root_uri.handler = root_get_handler;

    httpd_uri_t status_uri = {};
    status_uri.uri = "/status";
    status_uri.method = HTTP_GET;
    status_uri.handler = status_get_handler;

    httpd_uri_t logs_uri = {};
    logs_uri.uri = "/logs";
    logs_uri.method = HTTP_GET;
    logs_uri.handler = logs_get_handler;

    httpd_uri_t logs_dl_uri = {};
    logs_dl_uri.uri = "/logs/download";
    logs_dl_uri.method = HTTP_GET;
    logs_dl_uri.handler = logs_download_get_handler;

    httpd_uri_t favicon_uri = {};
    favicon_uri.uri = "/favicon.ico";
    favicon_uri.method = HTTP_GET;
    favicon_uri.handler = favicon_get_handler;

    httpd_uri_t restart_uri = {};
    restart_uri.uri = "/restart";
    restart_uri.method = HTTP_POST;
    restart_uri.handler = restart_post_handler;

    httpd_uri_t pre_close_buzzer_uri = {};
    pre_close_buzzer_uri.uri = "/settings/pre-close-buzzer";
    pre_close_buzzer_uri.method = HTTP_POST;
    pre_close_buzzer_uri.handler = pre_close_buzzer_post_handler;

    httpd_uri_t auto_close_uri = {};
    auto_close_uri.uri = "/settings/auto-close";
    auto_close_uri.method = HTTP_POST;
    auto_close_uri.handler = auto_close_settings_post_handler;

    httpd_uri_t close_schedule_uri = {};
    close_schedule_uri.uri = "/settings/close-schedule";
    close_schedule_uri.method = HTTP_POST;
    close_schedule_uri.handler = close_schedule_post_handler;

    httpd_uri_t firmware_update_uri = {};
    firmware_update_uri.uri = "/firmware/update";
    firmware_update_uri.method = HTTP_POST;
    firmware_update_uri.handler = firmware_update_post_handler;

    httpd_uri_t firmware_confirm_uri = {};
    firmware_confirm_uri.uri = "/firmware/confirm";
    firmware_confirm_uri.method = HTTP_POST;
    firmware_confirm_uri.handler = firmware_confirm_post_handler;

    httpd_uri_t firmware_cancel_uri = {};
    firmware_cancel_uri.uri = "/firmware/cancel";
    firmware_cancel_uri.method = HTTP_POST;
    firmware_cancel_uri.handler = firmware_cancel_post_handler;

    httpd_uri_t firmware_rollback_uri = {};
    firmware_rollback_uri.uri = "/firmware/rollback";
    firmware_rollback_uri.method = HTTP_POST;
    firmware_rollback_uri.handler = firmware_rollback_post_handler;

    httpd_uri_t admin_set_password_uri = {};
    admin_set_password_uri.uri = "/admin/set-password";
    admin_set_password_uri.method = HTTP_POST;
    admin_set_password_uri.handler = admin_set_password_post_handler;

    if (httpd_register_uri_handler(s_server, &root_uri) != ESP_OK) {
        httpd_stop(s_server);
        s_server = nullptr;
        return false;
    }
    if (httpd_register_uri_handler(s_server, &status_uri) != ESP_OK) {
        httpd_stop(s_server);
        s_server = nullptr;
        return false;
    }
    if (httpd_register_uri_handler(s_server, &logs_uri) != ESP_OK) {
        httpd_stop(s_server);
        s_server = nullptr;
        return false;
    }
    if (httpd_register_uri_handler(s_server, &logs_dl_uri) != ESP_OK) {
        httpd_stop(s_server);
        s_server = nullptr;
        return false;
    }
    if (httpd_register_uri_handler(s_server, &favicon_uri) != ESP_OK) {
        httpd_stop(s_server);
        s_server = nullptr;
        return false;
    }
    if (httpd_register_uri_handler(s_server, &restart_uri) != ESP_OK) {
        httpd_stop(s_server);
        s_server = nullptr;
        return false;
    }
    if (httpd_register_uri_handler(s_server, &pre_close_buzzer_uri) != ESP_OK) {
        ESP_LOGE(TAG, "Failed to register /settings/pre-close-buzzer handler");
        httpd_stop(s_server);
        s_server = nullptr;
        return false;
    }
    if (httpd_register_uri_handler(s_server, &auto_close_uri) != ESP_OK) {
        httpd_stop(s_server);
        s_server = nullptr;
        return false;
    }
    if (httpd_register_uri_handler(s_server, &close_schedule_uri) != ESP_OK) {
        httpd_stop(s_server);
        s_server = nullptr;
        return false;
    }
    if (httpd_register_uri_handler(s_server, &firmware_update_uri) != ESP_OK) {
        httpd_stop(s_server);
        s_server = nullptr;
        return false;
    }
    if (httpd_register_uri_handler(s_server, &firmware_confirm_uri) != ESP_OK) {
        httpd_stop(s_server);
        s_server = nullptr;
        return false;
    }
    if (httpd_register_uri_handler(s_server, &firmware_cancel_uri) != ESP_OK) {
        httpd_stop(s_server);
        s_server = nullptr;
        return false;
    }
    if (httpd_register_uri_handler(s_server, &firmware_rollback_uri) != ESP_OK) {
        httpd_stop(s_server);
        s_server = nullptr;
        return false;
    }
    httpd_uri_t change_password_uri = {};
    change_password_uri.uri = "/admin/change-password";
    change_password_uri.method = HTTP_POST;
    change_password_uri.handler = admin_change_password_post_handler;
    httpd_uri_t activity_uri = {};
    activity_uri.uri = "/activity";
    activity_uri.method = HTTP_GET;
    activity_uri.handler = activity_get_handler;
    if (httpd_register_uri_handler(s_server, &change_password_uri) != ESP_OK ||
        httpd_register_uri_handler(s_server, &activity_uri) != ESP_OK) {
        httpd_stop(s_server);
        s_server = nullptr;
        return false;
    }
    if (httpd_register_uri_handler(s_server, &admin_set_password_uri) != ESP_OK) {
        httpd_stop(s_server);
        s_server = nullptr;
        return false;
    }

    httpd_uri_t device_name_uri = {};
    device_name_uri.uri = "/settings/device-name";
    device_name_uri.method = HTTP_POST;
    device_name_uri.handler = device_name_post_handler;

    httpd_uri_t control_door_uri = {};
    control_door_uri.uri = "/control/door";
    control_door_uri.method = HTTP_POST;
    control_door_uri.handler = control_door_post_handler;

    httpd_uri_t control_light_uri = {};
    control_light_uri.uri = "/control/light";
    control_light_uri.method = HTTP_POST;
    control_light_uri.handler = control_light_post_handler;

    httpd_uri_t control_lock_uri = {};
    control_lock_uri.uri = "/control/lock";
    control_lock_uri.method = HTTP_POST;
    control_lock_uri.handler = control_lock_post_handler;

    httpd_uri_t peers_uri = {};
    peers_uri.uri = "/peers";
    peers_uri.method = HTTP_GET;
    peers_uri.handler = peers_get_handler;

    if (httpd_register_uri_handler(s_server, &device_name_uri) != ESP_OK ||
        httpd_register_uri_handler(s_server, &control_door_uri) != ESP_OK ||
        httpd_register_uri_handler(s_server, &control_light_uri) != ESP_OK ||
        httpd_register_uri_handler(s_server, &control_lock_uri) != ESP_OK ||
        httpd_register_uri_handler(s_server, &peers_uri) != ESP_OK) {
        httpd_stop(s_server);
        s_server = nullptr;
        return false;
    }

    ESP_LOGI(TAG, "Diagnostics web server started on port %d", DIAG_WEB_PORT);
    return true;
}

// httpd_start() needs LWIP's core TCP/IP task already running, which
// esp_netif_init() (called from WiFi setup, in a different task than
// app_main()) is responsible for starting. Calling httpd_start() before
// that's happened crashes with "assert failed: tcpip_send_msg_wait_sem
// ... Invalid mbox" - and since app_main() has no guaranteed ordering
// relative to when WiFi setup actually runs, we can't just call
// start_httpd_server() directly from diag_webserver_start(). Poll for an
// assigned IP instead, which can only happen after the network stack is
// genuinely ready, then start the server from this dedicated task.
static void wait_for_network_and_start_task(void *arg)
{
    ESP_LOGI(TAG, "Waiting for network before starting diagnostics web server...");

    esp_netif_t *netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    esp_netif_ip_info_t ip_info;
    int attempts = 0;

    while (true) {
        bool have_netif = (netif != nullptr);
        bool have_ip = have_netif &&
                        esp_netif_get_ip_info(netif, &ip_info) == ESP_OK &&
                        ip_info.ip.addr != 0;

        if (have_ip) {
            break;
        }

        attempts++;
        if (attempts % 10 == 0) {
            // Log roughly every 5s so a stuck wait is visible instead of silent.
            ESP_LOGW(TAG, "Still waiting for network (netif=%s, attempt %d)...",
                     have_netif ? "found" : "NULL - ifkey WIFI_STA_DEF not registered yet", attempts);
            // If the netif key never resolves, retry the lookup - it may not
            // have been registered yet when this task first ran.
            if (!have_netif) {
                netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
            }
        }

        vTaskDelay(pdMS_TO_TICKS(500));
    }

    ESP_LOGI(TAG, "Network ready, starting diagnostics web server...");
    init_device_identity();
    while (!init_admin_credentials() || !start_httpd_server()) {
        // Do not accept an OTA image before its recovery interface works.
        vTaskDelay(pdMS_TO_TICKS(5000));
    }
    s_server_started_once = true;

    // Advertise http://gdo-blaq-xxxxxx.local:8080/ so the diagnostics page doesn't
    // require hunting for the device's IP. mdns_init() is safe to call even
    // though esp_hap_core (HomeKit) already calls it during hap_start() -
    // the real implementation just returns ESP_OK if already initialized,
    // regardless of which task got there first. Overriding the hostname
    // afterward (HomeKit itself leaves it at the generic default "MyHost")
    // is a global mDNS responder setting, not per-service, so it also
    // renames the existing HAP service's host reference - harmless, since
    // HomeKit pairing identity lives in the HAP service's TXT/instance
    // records, not the hostname.
    //
    // The hostname carries the same device-unique MAC bytes as the accessory
    // name. A fixed "gdo-blaq" made two units contend for it (mDNS renames
    // one to gdo-blaq-2), and when they sit on networks joined by an mDNS
    // reflector the HAP service's host reference could end up pointing at
    // the other unit or a stale address.
    char mdns_inst[48];
    format_display_name(mdns_inst, sizeof(mdns_inst));
    mdns_txt_item_t http_txt[2] = {
        { "app", "gdo-blaq" },
        { "id", s_device_id },
    };
    esp_err_t mdns_err = mdns_init();
    if (mdns_err == ESP_OK) {
        mdns_hostname_set(s_mdns_host);
        mdns_instance_name_set(mdns_inst);
        mdns_service_add(mdns_inst, "_http", "_tcp", DIAG_WEB_PORT, http_txt, 2);
        s_mdns_started = true;
        ESP_LOGI(TAG, "mDNS advertised as http://%s.local:%d/ (%s)", s_mdns_host, DIAG_WEB_PORT, mdns_inst);
    } else {
        ESP_LOGW(TAG, "mdns_init() failed: %s - diagnostics page will only be reachable by IP",
                 esp_err_to_name(mdns_err));
    }

    // Reaching here proves this image can bring up WiFi and the diagnostics
    // server, which is as good a "boot succeeded" signal as this app has.
    // If a newly-OTA'd image never gets this far (crash loop, can't join
    // WiFi), CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE means the bootloader
    // reverts to the previous image on the next reset instead of leaving
    // the device stuck - this call is what cancels that pending rollback.
    // Safe to call unconditionally; it's a no-op if no rollback is pending.
    esp_err_t mark_valid_err = esp_ota_mark_app_valid_cancel_rollback();
    const esp_partition_t *running = esp_ota_get_running_partition();
    if (mark_valid_err == ESP_OK && running && !ota_block_slot(running, false))
        ESP_LOGW(TAG, "Could not record running OTA slot eligibility");
    if (mark_valid_err != ESP_OK) {
        ESP_LOGW(TAG, "esp_ota_mark_app_valid_cancel_rollback() returned %s",
                 esp_err_to_name(mark_valid_err));
    }

    vTaskDelete(NULL);
}

// Call after a WiFi reconnect (interface went down and came back up). Only
// acts if the server was already running - if it's null, either it was
// never started yet or wait_for_network_and_start_task is still in the
// process of starting it for the first time, and this avoids racing that.
//
// The stop/start runs on its own task. This is called from the WiFi/IP event
// handler, which runs on the default event loop's task: its stack is only
// CONFIG_ESP_SYSTEM_EVENT_TASK_STACK_SIZE (2304 bytes), and start_httpd_server()
// builds the config and every URI handler record on the stack, which overflowed
// it when the network came back.
static volatile bool s_restart_task_running = false;
static volatile bool s_restart_again = false;

static void diag_restart_task(void *arg)
{
    do {
        s_restart_again = false;
        while (s_ota_upload_in_progress) {
            vTaskDelay(pdMS_TO_TICKS(500));
        }
        ESP_LOGI(TAG, "Restarting diagnostics web server after network change");
        if (s_server) {
            httpd_stop(s_server);
            s_server = nullptr;
        }
        if (!start_httpd_server()) {
            ESP_LOGE(TAG, "Diagnostics web server did not restart - will retry on the next network event");
        }
        // A network event that arrived mid-restart gets one more pass.
    } while (s_restart_again);
    s_restart_task_running = false;
    vTaskDelete(NULL);
}

extern "C" void diag_webserver_restart(void)
{
    if (!s_server && !s_server_started_once) {
        return;
    }
    if (s_restart_task_running) {
        s_restart_again = true;
        return;
    }
    s_restart_task_running = true;
    if (xTaskCreate(diag_restart_task, "diag_net_restart", 6144, NULL,
                    tskIDLE_PRIORITY + 1, NULL) != pdPASS) {
        s_restart_task_running = false;
        ESP_LOGE(TAG, "Could not start the diagnostics web server restart task");
    }
}

void diag_webserver_start(void)
{
    ESP_LOGI(TAG, "diag_webserver_start() called");

    // In-memory only, by design - see log_ring_buffer.h. 64KB holds roughly
    // several minutes to tens of minutes of typical activity depending on
    // how chatty the door is; tune if you want more/less history.
    log_ring_buffer_init(LOG_BUFFER_CAPACITY);
    ensure_log_scratch_buffer(LOG_BUFFER_CAPACITY);

    // Safe to call this immediately from app_main() - the actual httpd
    // startup is deferred until the network is confirmed ready (see
    // wait_for_network_and_start_task above).
    xTaskCreate(wait_for_network_and_start_task, "diag_web_wait", 6144, NULL,
                tskIDLE_PRIORITY + 1, NULL);
}
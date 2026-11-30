"""Host C++ tests for device label and web control endpoints in diag_webserver.cpp."""
import unittest
from test_regressions import ROOT, function, run_c


COMMON_STUBS = f'#include "{ROOT}/main/form_parse.h"\n' + r'''
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#define ESP_OK 0
#define ESP_FAIL -1
#define ESP_ERR_INVALID_STATE 0x103
#define ESP_ERR_NVS_NOT_FOUND 0x1102
#define NVS_READWRITE 1
#define HTTPD_400_BAD_REQUEST 400
#define HTTPD_401_UNAUTHORIZED 401
#define HTTPD_403_FORBIDDEN 403
#define HTTPD_RESP_USE_STRLEN -1
#define TAG "TEST"
#define DEVICE_NAME_MAX_LEN 32
#define DEVICE_NAME_NVS_KEY "dev_name"
#define TGT_OPEN 0
#define TGT_CLOSED 1
#define ESP_LOGI(...) ((void)0)
#define ESP_LOGW(...) ((void)0)
#define ESP_LOGE(...) ((void)0)

typedef int esp_err_t;
typedef int nvs_handle_t;
static const char *esp_err_to_name(esp_err_t) { return "ERR"; }

enum gdo_obstruction_state_t {
    GDO_OBSTRUCTION_STATE_OBSTRUCTED = 0,
    GDO_OBSTRUCTION_STATE_CLEAR = 1,
    GDO_OBSTRUCTION_STATE_MAX = 2,
};

struct gdo_status_t {
    bool synced;
    gdo_obstruction_state_t obstruction;
};

struct httpd_req_t {
    bool authorized;
    const char *body;
    int content_len;
    int body_pos;
    int status;
    std::string status_str;
    std::string resp_type;
    std::string resp_body;
};

static char s_device_id[7] = "78626C";
static char s_device_name[DEVICE_NAME_MAX_LEN + 1] = "";
static bool s_mdns_started = true;

static std::string nvs_saved_name;
static bool nvs_has_name = false;
static std::string mdns_global_inst;
static std::string mdns_http_inst;

static bool authorize_mutation(httpd_req_t *req) {
    if (!req->authorized) {
        req->status = HTTPD_401_UNAUTHORIZED;
        return false;
    }
    return true;
}

static int httpd_req_recv(httpd_req_t *req, char *buf, size_t max_len) {
    int rem = req->content_len - req->body_pos;
    if (rem <= 0) return 0;
    int n = (int)max_len < rem ? (int)max_len : rem;
    memcpy(buf, req->body + req->body_pos, (size_t)n);
    req->body_pos += n;
    return n;
}

static void httpd_resp_send_err(httpd_req_t *req, int code, const char *msg) {
    req->status = code;
    req->resp_body = msg ? msg : "";
}
static void httpd_resp_send_500(httpd_req_t *req) { req->status = 500; }
static void httpd_resp_set_status(httpd_req_t *req, const char *st) {
    req->status_str = st ? st : "";
    req->status = atoi(st ? st : "0");
}
static void httpd_resp_set_type(httpd_req_t *req, const char *t) { req->resp_type = t ? t : ""; }
static esp_err_t httpd_resp_send(httpd_req_t *req, const char *buf, int len) {
    if (req->status == 0) req->status = 200;
    if (!buf) {
        req->resp_body.clear();
    } else if (len == HTTPD_RESP_USE_STRLEN) {
        req->resp_body = buf;
    } else {
        req->resp_body.assign(buf, (size_t)len);
    }
    return ESP_OK;
}

static esp_err_t nvs_open(const char *, int, nvs_handle_t *h) { *h = 1; return ESP_OK; }
static esp_err_t nvs_set_str(nvs_handle_t, const char *, const char *val) {
    nvs_saved_name = val;
    nvs_has_name = true;
    return ESP_OK;
}
static esp_err_t nvs_erase_key(nvs_handle_t, const char *) {
    if (!nvs_has_name) return ESP_ERR_NVS_NOT_FOUND;
    nvs_saved_name.clear();
    nvs_has_name = false;
    return ESP_OK;
}
static esp_err_t nvs_commit(nvs_handle_t) { return ESP_OK; }
static void nvs_close(nvs_handle_t) {}
static esp_err_t mdns_instance_name_set(const char *inst) { mdns_global_inst = inst; return ESP_OK; }
static esp_err_t mdns_service_instance_name_set(const char *, const char *, const char *inst) {
    mdns_http_inst = inst;
    return ESP_OK;
}

static gdo_status_t g_status = {true, GDO_OBSTRUCTION_STATE_CLEAR};
static esp_err_t g_door_open_rc = ESP_OK;
static esp_err_t g_door_close_rc = ESP_OK;
static int g_open_calls = 0, g_close_calls = 0;
static int g_light_on_calls = 0, g_light_off_calls = 0, g_light_toggle_calls = 0;
static int g_lock_calls = 0, g_unlock_calls = 0;
static int g_hk_target_calls = 0, g_hk_last_target = -1;

static esp_err_t gdo_get_status(gdo_status_t *out) { *out = g_status; return ESP_OK; }
static esp_err_t gdo_control_open(void) { ++g_open_calls; return g_door_open_rc; }
static esp_err_t gdo_control_close(void) { ++g_close_calls; return g_door_close_rc; }
static esp_err_t gdo_light_on(void) { ++g_light_on_calls; return ESP_OK; }
static esp_err_t gdo_light_off(void) { ++g_light_off_calls; return ESP_OK; }
static esp_err_t gdo_light_toggle(void) { ++g_light_toggle_calls; return ESP_OK; }
static esp_err_t gdo_lock(void) { ++g_lock_calls; return ESP_OK; }
static esp_err_t gdo_unlock(void) { ++g_unlock_calls; return ESP_OK; }
static void notify_homekit_target_door_state_change(int tgt) { ++g_hk_target_calls; g_hk_last_target = tgt; }
static void activity_record(const char *, const char *) {}

static httpd_req_t make_req(bool auth, const char *body) {
    httpd_req_t r{};
    r.authorized = auth;
    r.body = body;
    r.content_len = (int)strlen(body);
    return r;
}
'''


class WebControlTests(unittest.TestCase):
    def _extract_web_functions(self):
        sigs = (
            'static bool validate_device_name(',
            'static void format_display_name(',
            'static void json_escape_copy(',
            'static esp_err_t device_name_post_handler(',
            'static bool read_small_form_body(',
            'static esp_err_t control_door_post_handler(',
            'static esp_err_t control_light_post_handler(',
            'static esp_err_t control_lock_post_handler(',
        )
        return '\n'.join(function('main/diag_webserver.cpp', s) for s in sigs)

    def test_validate_device_name_and_post_handler(self):
        code = COMMON_STUBS + self._extract_web_functions() + r'''
int main() {
    char out[33];
    // Trims whitespace and accepts printable ASCII up to 32 chars.
    assert(validate_device_name("  Single Garage Door  ", out, sizeof(out)));
    assert(strcmp(out, "Single Garage Door") == 0);
    // Empty or whitespace-only clears cleanly.
    assert(validate_device_name("   \t\r\n ", out, sizeof(out)));
    assert(out[0] == '\0');
    // Boundary: 32 accepted, 33 rejected.
    assert(validate_device_name("12345678901234567890123456789012", out, sizeof(out)));
    assert(strlen(out) == 32);
    assert(!validate_device_name("123456789012345678901234567890123", out, sizeof(out)));
    // Control chars and non-ASCII rejected.
    assert(!validate_device_name("Bad\x07Name", out, sizeof(out)));
    assert(!validate_device_name("Bad\x7fName", out, sizeof(out)));
    assert(!validate_device_name("Door \xC3\xA9", out, sizeof(out)));

    // Unauthorized request must fail closed without touching NVS/mDNS.
    httpd_req_t r = make_req(false, "name=Single%20Door");
    assert(device_name_post_handler(&r) == ESP_FAIL && r.status == 401);
    assert(!nvs_has_name && s_device_name[0] == '\0');

    // Missing or too-long label returns 400.
    r = make_req(true, "other=foo");
    assert(device_name_post_handler(&r) == ESP_FAIL && r.status == 400);
    r = make_req(true, "name=123456789012345678901234567890123");
    assert(device_name_post_handler(&r) == ESP_FAIL && r.status == 400);

    // Valid label persists to NVS, updates mDNS, and returns escaped JSON.
    r = make_req(true, "name=%20Single%20%22Bay%22%20Door%20");
    assert(device_name_post_handler(&r) == ESP_OK && r.status == 200);
    assert(nvs_has_name && nvs_saved_name == "Single \"Bay\" Door");
    assert(strcmp(s_device_name, "Single \"Bay\" Door") == 0);
    assert(mdns_global_inst == "Single \"Bay\" Door");
    assert(mdns_http_inst == "Single \"Bay\" Door");
    assert(r.resp_body.find("\\\"Bay\\\"") != std::string::npos);

    // Clearing label resets to MAC default ("Garage Door 78626C") and erases NVS key.
    r = make_req(true, "name=");
    assert(device_name_post_handler(&r) == ESP_OK && r.status == 200);
    assert(!nvs_has_name && s_device_name[0] == '\0');
    assert(mdns_global_inst == "Garage Door 78626C");
    assert(mdns_http_inst == "Garage Door 78626C");
    assert(r.resp_body == "{\"device_name\":\"Garage Door 78626C\",\"custom_name\":\"\"}");
    return 0;
}
'''
        run_c(code, cpp=True)

    def test_door_light_lock_control_handlers(self):
        code = COMMON_STUBS + self._extract_web_functions() + r'''
int main() {
    // Unauthorized calls must never dispatch to gdo_*.
    httpd_req_t r = make_req(false, "action=open");
    assert(control_door_post_handler(&r) == ESP_FAIL && r.status == 401);
    r = make_req(false, "state=on");
    assert(control_light_post_handler(&r) == ESP_FAIL && r.status == 401);
    r = make_req(false, "state=lock");
    assert(control_lock_post_handler(&r) == ESP_FAIL && r.status == 401);
    assert(g_open_calls == 0 && g_light_on_calls == 0 && g_lock_calls == 0);

    // Invalid parameters must return 400 even when unsynced.
    g_status = {false, GDO_OBSTRUCTION_STATE_CLEAR};
    r = make_req(true, "action=toggle");
    assert(control_door_post_handler(&r) == ESP_FAIL && r.status == 400);
    r = make_req(true, "state=blink");
    assert(control_light_post_handler(&r) == ESP_FAIL && r.status == 400);
    r = make_req(true, "state=jam");
    assert(control_lock_post_handler(&r) == ESP_FAIL && r.status == 400);

    // Valid params while unsynced must return 409 Conflict.
    r = make_req(true, "action=open");
    assert(control_door_post_handler(&r) == ESP_FAIL && r.status == 409);
    r = make_req(true, "state=on");
    assert(control_light_post_handler(&r) == ESP_FAIL && r.status == 409);
    r = make_req(true, "state=lock");
    assert(control_lock_post_handler(&r) == ESP_FAIL && r.status == 409);
    assert(g_open_calls == 0 && g_light_on_calls == 0 && g_lock_calls == 0);

    // Obstructed sensor blocks close (409) but still permits open.
    g_status = {true, GDO_OBSTRUCTION_STATE_OBSTRUCTED};
    r = make_req(true, "action=close");
    assert(control_door_post_handler(&r) == ESP_FAIL && r.status == 409);
    assert(g_close_calls == 0 && g_hk_target_calls == 0);
    r = make_req(true, "action=open");
    assert(control_door_post_handler(&r) == ESP_OK && r.status == 200);
    assert(g_open_calls == 1 && g_hk_target_calls == 1 && g_hk_last_target == TGT_OPEN);

    // Clear obstruction allows close and notifies HomeKit target CLOSED.
    g_status = {true, GDO_OBSTRUCTION_STATE_CLEAR};
    r = make_req(true, "action=close");
    assert(control_door_post_handler(&r) == ESP_OK && r.status == 200);
    assert(g_close_calls == 1 && g_hk_target_calls == 2 && g_hk_last_target == TGT_CLOSED);

    // Duplicate close during active warning surfaces 409 Conflict.
    g_door_close_rc = ESP_ERR_INVALID_STATE;
    r = make_req(true, "action=close");
    assert(control_door_post_handler(&r) == ESP_FAIL && r.status == 409);
    assert(g_hk_target_calls == 2);
    g_door_close_rc = ESP_OK;

    // Light & lock dispatch to the right gdolib commands.
    r = make_req(true, "state=on");     assert(control_light_post_handler(&r) == ESP_OK);
    r = make_req(true, "state=off");    assert(control_light_post_handler(&r) == ESP_OK);
    r = make_req(true, "state=toggle"); assert(control_light_post_handler(&r) == ESP_OK);
    r = make_req(true, "state=lock");   assert(control_lock_post_handler(&r) == ESP_OK);
    r = make_req(true, "state=unlock"); assert(control_lock_post_handler(&r) == ESP_OK);
    assert(g_light_on_calls == 1 && g_light_off_calls == 1 && g_light_toggle_calls == 1);
    assert(g_lock_calls == 1 && g_unlock_calls == 1);
    return 0;
}
'''
        run_c(code, cpp=True)

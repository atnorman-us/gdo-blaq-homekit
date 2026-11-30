"""Host checks compile the production C routines with hardware boundaries stubbed."""
import pathlib, subprocess, tempfile, unittest
ROOT = pathlib.Path(__file__).resolve().parents[1]

def function(path, signature):
    source = (ROOT / path).read_text()
    start = source.index(signature)
    brace = source.index('{', start)
    depth = 1
    end = brace + 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    return source[start:end]

def run_c(source, cpp=False):
    with tempfile.TemporaryDirectory() as d:
        src = pathlib.Path(d) / ('test.cpp' if cpp else 'test.c')
        src.write_text(source)
        exe = pathlib.Path(d) / 'test'
        subprocess.run(['c++' if cpp else 'cc', '-fsanitize=address,undefined', '-g', str(src), '-o', str(exe)], check=True)
        result = subprocess.run([str(exe)], capture_output=True, text=True)
        assert result.returncode == 0, result.stderr

class RegressionTests(unittest.TestCase):
    def test_provisioning_rejects_oversized_tokens(self):
        http = 'components/nvs_wifi_connect/source/nvs_wifi_connect_http_server.c'
        parser = function(http, 'static int json_unescape(') + '\n' + function(http, 'static esp_err_t json_to_str_parm(')
        run_c('#include <stdio.h>\n#include <string.h>\n#include <assert.h>\n'
              '#include "' + str(ROOT / 'components/nvs_wifi_connect/private_include/jsmn.h') + '"\n'
              'typedef int esp_err_t;\n#define ESP_FAIL -1\n#define ESP_OK 0\n' + parser + r'''
int main(void) {
 char key[16], value[64], input[256];
 snprintf(input,sizeof(input),"{\"name\":\"%080d\",\"msg\":\"x\"}",0);
 assert(json_to_str_parm(input,key,value) == ESP_FAIL);
 assert(json_to_str_parm("{}",key,value) == ESP_FAIL);
 assert(json_to_str_parm("{\"name\":\"a\"}",key,value) == ESP_FAIL);
 assert(json_to_str_parm("{\"name\":\"a\",\"msg\":\"b\"}",key,value) == ESP_OK);
 assert(!strcmp(key,"a") && !strcmp(value,"b"));
 assert(json_to_str_parm("{\"name\":\"nvsStaPass\",\"msg\":\"p\\\"a\\\\s/s\"}",key,value) == ESP_OK);
 assert(!strcmp(value,"p\"a\\s/s"));
 assert(json_to_str_parm("{\"name\":\"a\",\"msg\":\"\\u0041\"}",key,value) == ESP_FAIL);
 /* 63-char WPA2 password containing " and \ has escaped length > 64 but decoded length 63. */
 assert(json_to_str_parm("{\"name\":\"nvsStaPass\",\"msg\":\"1234567890123456789012345678901234567890123456789012345678901\\\"\\\\\"}",key,value) == ESP_OK);
 assert(strlen(value) == 63 && value[61] == '"' && value[62] == '\\');
 /* 64 decoded chars still overflows value[64] and must fail. */
 assert(json_to_str_parm("{\"name\":\"nvsStaPass\",\"msg\":\"12345678901234567890123456789012345678901234567890123456789012\\\"\\\\\"}",key,value) == ESP_FAIL);
 return 0;
}''')

    def test_nvs_wifi_connect_supports_open_sta_and_open_custom_ap(self):
        fn = function('components/nvs_wifi_connect/source/nvs_wifi_connect.c', 'esp_err_t nvs_wifi_connect(void)')
        run_c(r'''
#include <assert.h>
#include <stdbool.h>
#include <string.h>
#define ESP_OK 0
#define ESP_FAIL -1
#define ESP_ERR_INVALID_ARG 0x102
#define ESP_ERR_NVS_NOT_FOUND 0x1102
#define ESP_ERR_NVS_NO_FREE_PAGES 0x110d
#define ESP_ERR_NVS_NEW_VERSION_FOUND 0x1110
#define ESP_ERROR_CHECK(x) ((void)(x))
#define ESP_LOGE(...) ((void)0)
#define TAG "t"
#define NVS_STA_AP_DEFAULT_MODE_KEY "nvsApStaMode"
#define NVS_WIFI_CONNECT_MODE_STA "modeSta"
#define NVS_STA_ESP_WIFI_SSID_KEY "nvsStaSsid"
#define NVS_STA_ESP_WIFI_PASS_KEY "nvsStaPass"
#define NVS_AP_ESP_WIFI_SSID_KEY "nvsApSsid"
#define NVS_AP_ESP_WIFI_PASS_KEY "nvsApPass"
#define CONFIG_DEFAULT_AP_ESP_WIFI_SSID "konnected-blaq-hk"
#define CONFIG_DEFAULT_AP_ESP_WIFI_PASS ""
typedef int esp_err_t;
static const char *kv_mode, *kv_sta_ssid, *kv_sta_pass, *kv_ap_ssid, *kv_ap_pass;
static char last_sta_ssid[64], last_sta_pass[64], last_ap_ssid[64], last_ap_pass[64];
static int sta_calls, ap_calls, sta_result;
static esp_err_t nvs_flash_init(void) { return ESP_OK; }
static esp_err_t nvs_flash_erase(void) { return ESP_OK; }
static esp_err_t esp_netif_init(void) { return ESP_OK; }
static esp_err_t esp_event_loop_create_default(void) { return ESP_OK; }
static esp_err_t nvs_get_key_value_str(char *key, char *val) {
 const char *v = !strcmp(key, NVS_STA_AP_DEFAULT_MODE_KEY) ? kv_mode :
                 !strcmp(key, NVS_STA_ESP_WIFI_SSID_KEY) ? kv_sta_ssid :
                 !strcmp(key, NVS_STA_ESP_WIFI_PASS_KEY) ? kv_sta_pass :
                 !strcmp(key, NVS_AP_ESP_WIFI_SSID_KEY) ? kv_ap_ssid :
                 !strcmp(key, NVS_AP_ESP_WIFI_PASS_KEY) ? kv_ap_pass : NULL;
 if (!v) return ESP_ERR_NVS_NOT_FOUND;
 strncpy(val, v, 63); val[63] = 0; return ESP_OK;
}
static esp_err_t init_sta(char *s, char *p) { ++sta_calls; strcpy(last_sta_ssid, s); strcpy(last_sta_pass, p); return sta_result; }
static void init_softap(char *s, char *p) { ++ap_calls; strcpy(last_ap_ssid, s); strcpy(last_ap_pass, p); }
''' + fn + r'''
int main(void) {
 // Fresh device joining an open STA network (nvsStaPass key never written to NVS).
 kv_mode = "modeSta"; kv_sta_ssid = "OpenWiFi"; kv_sta_pass = NULL; kv_ap_ssid = NULL; kv_ap_pass = NULL;
 sta_result = ESP_OK; sta_calls = ap_calls = 0;
 assert(nvs_wifi_connect() == ESP_OK);
 assert(sta_calls == 1 && ap_calls == 0 && !strcmp(last_sta_ssid, "OpenWiFi") && last_sta_pass[0] == 0);

 // Fresh device creating an open custom AP (nvsApPass key never written to NVS).
 kv_mode = "modeAp"; kv_ap_ssid = "MyCustomAP"; kv_ap_pass = NULL;
 sta_calls = ap_calls = 0;
 assert(nvs_wifi_connect() == ESP_OK);
 assert(sta_calls == 0 && ap_calls == 1 && !strcmp(last_ap_ssid, "MyCustomAP") && last_ap_pass[0] == 0);
 return 0;
}''')

    def test_warning_failure_never_calls_completion(self):
        fn = function('main/pre_close_warning.c', 'esp_err_t pre_close_warning_run_async(')
        # The fixed API returns an error; both APIs exercise the same fault paths.
        source = r'''
#include <stdint.h>
#include <stdlib.h>
#include <assert.h>
typedef int esp_err_t;
#define ESP_OK 0
#define ESP_ERR_NO_MEM 1
#define ESP_ERR_INVALID_STATE 2
#define ESP_LOGE(...) ((void)0)
#define pdPASS 1
#define tskIDLE_PRIORITY 0
static int calls, allocations, fail_alloc;
typedef struct { uint32_t duration_ms; void (*on_complete)(void); } warning_task_args_t;
static void *pvPortMalloc(size_t n) { if(fail_alloc) return NULL; allocations++; return malloc(n); }
static void vPortFree(void *p) { allocations--; free(p); }
static int xTaskCreate(void *a, const char*b,int c,void*d,int e,void*f) { return 0; }
static void warning_task(void *p) {}
static void complete(void) { calls++; }
'''
        run_c(source + fn + r'''
int main(void) {
 fail_alloc=1; pre_close_warning_run_async(5000,complete); assert(calls==0);
 fail_alloc=0; pre_close_warning_run_async(5000,complete); assert(calls==0 && allocations==0);
}''')

if __name__ == '__main__': unittest.main()

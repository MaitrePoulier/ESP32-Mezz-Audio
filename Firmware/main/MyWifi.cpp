// WiFi for the time sync (SNTP), the console (wifi list|scan|connect|forget), the Wi-Fi screen (WifiScreen.cpp) and
// the web radio (MyWifiStreamStart / Stop: the only use that keeps the driver up, while the Bluetooth is off)
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"

#include "esp_log.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_netif_sntp.h"
#include "esp_err.h"
#include "esp_heap_caps.h"
#include "Config.h"
#include "MyWifi.h"
#include "Console.h"   // wifi list and wifi scan display
#include "nvs_flash.h"
#include "nvs.h"
#include "freertos/event_groups.h"

static const char *TAG = "MyWifi";

// The WiFi driver only exists for the duration of one operation (time sync at boot, wifi connect, wifi scan):
// wifi_driver_up() (esp_wifi_init + network interface) ... wifi_driver_down() (esp_wifi_stop + esp_wifi_deinit).
// esp_wifi_init takes about 45 KB of main internal SRAM; if it kept it, LVGL would spill into slow memory (widgets
// demo 270 ms per frame instead of 47 ms, measured 2026-11-06).
static constexpr int WIFI_MAX_RETRY = 5;   // Reconnection attempts during a sync
static constexpr uint32_t WIFI_SYNC_TIMEOUT_MS = 30000;   // SNTP time, all attempts together
static constexpr int WIFI_SYNC_ATTEMPTS = 3;              // SNTP requests within WIFI_SYNC_TIMEOUT_MS
static int s_retry = 0;
static bool s_no_reconnect = true;         // No automatic connection (scan, radio stopped)
static SemaphoreHandle_t s_wifi_lock = nullptr; // One WiFi operation at a time (boot / console / Wi-Fi screen)
static volatile bool s_wifi_stopped = false;     // MyWifiStop(): no WiFi operation any more until the next restart
static volatile bool s_wifi_enabled = true;      // Wi-Fi screen switch (NVS key "enabled"): false blocks the radio
static esp_netif_t *s_sta_netif = nullptr;       // Station interface, only between wifi_driver_up and _down
static bool s_migration_done = false;            // One-time import of the network saved by older firmware
static volatile bool s_stream_active = false;    // Web radio: driver kept up, reconnects forever; other operations refused
static volatile bool s_stream_has_ip = false;

// List of the saved networks, kept in NVS (namespace "wifi_list").
// The WiFi driver keeps only one network: it is switched to RAM storage, this list is the reference.
// NOTE: NVS is not encrypted (CONFIG_NVS_ENCRYPTION disabled): passwords are stored in clear in flash.
static constexpr int WIFI_MAX_NETWORKS = 10;
static constexpr uint32_t WIFI_CONNECT_TIMEOUT_MS = 15000;   // Per network tried
static constexpr uint16_t WIFI_SCAN_MAX_RECORDS = 32;
static constexpr const char *WIFI_NVS_NAMESPACE = "wifi_list";

struct WifiNetwork {
    char ssid[33];       // 32 characters max + '\0'
    char password[65];   // 64 characters max (hexadecimal key) + '\0'
};
static WifiNetwork s_networks[WIFI_MAX_NETWORKS] = {};
static int s_network_count = 0;

static EventGroupHandle_t s_wifi_events = nullptr;
static constexpr EventBits_t WIFI_GOT_IP_BIT = BIT0;
static constexpr EventBits_t WIFI_FAIL_BIT   = BIT1;


// Network saved in NVS by the WiFi driver (CONFIG_ESP_WIFI_NVS_ENABLED)?
static bool wifi_has_credentials(void)
{
    wifi_config_t conf = {};
    return esp_wifi_get_config(WIFI_IF_STA, &conf) == ESP_OK && conf.sta.ssid[0] != 0;
}

static void networks_load(void)
{
    s_network_count = 0;
    nvs_handle_t nvs;
    if (nvs_open(WIFI_NVS_NAMESPACE, NVS_READONLY, &nvs) != ESP_OK) return;   // Nothing saved
    uint8_t count = 0;
    size_t size = sizeof(s_networks);
    if (nvs_get_u8(nvs, "count", &count) == ESP_OK && count <= WIFI_MAX_NETWORKS &&
        nvs_get_blob(nvs, "list", s_networks, &size) == ESP_OK && size == count * sizeof(WifiNetwork)) {
        s_network_count = count;
    }
    nvs_close(nvs);
}

static esp_err_t networks_save(void)
{
    nvs_handle_t nvs;
    esp_err_t err = nvs_open(WIFI_NVS_NAMESPACE, NVS_READWRITE, &nvs);
    if (err != ESP_OK) return err;
    err = nvs_set_u8(nvs, "count", (uint8_t)s_network_count);
    if (err == ESP_OK) err = nvs_set_blob(nvs, "list", s_networks, s_network_count * sizeof(WifiNetwork));
    if (err == ESP_OK) err = nvs_commit(nvs);
    nvs_close(nvs);
    if (err != ESP_OK) ESP_LOGE(TAG, "Enregistrement des réseaux WiFi en NVS : %s", esp_err_to_name(err));
    return err;
}

// Wi-Fi switch saved in NVS (same namespace as the list). Absent: enabled.
static void enabled_load(void)
{
    nvs_handle_t nvs;
    if (nvs_open(WIFI_NVS_NAMESPACE, NVS_READONLY, &nvs) != ESP_OK) return;
    uint8_t enabled = 1;
    if (nvs_get_u8(nvs, "enabled", &enabled) == ESP_OK) s_wifi_enabled = (enabled != 0);
    nvs_close(nvs);
}

// Radio operations allowed: WiFi initialised, not stopped by MyWifiStop, switched on
static bool wifi_usable(void)
{
    return s_wifi_lock != nullptr && !s_wifi_stopped && s_wifi_enabled && !s_stream_active;
}

static int networks_find(const char *ssid)
{
    for (int i = 0; i < s_network_count; i++) {
        if (strcmp(s_networks[i].ssid, ssid) == 0) return i;
    }
    return -1;
}

static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        // Nothing: the connection is started explicitly by wifi_sync() after the scan
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        if (s_stream_active && !s_no_reconnect) {
            // Web radio: try again as long as it plays (the radio task reconnects its stream once the IP is back)
            const wifi_event_sta_disconnected_t *event = static_cast<const wifi_event_sta_disconnected_t *>(data);
            if (s_stream_has_ip) ESP_LOGW(TAG, "WiFi perdu (raison %d) : reconnexion", event->reason);
            s_stream_has_ip = false;
            vTaskDelay(pdMS_TO_TICKS(500));
            esp_wifi_connect();
            return;
        }
        if (s_no_reconnect) return;
        const wifi_event_sta_disconnected_t *event = static_cast<const wifi_event_sta_disconnected_t *>(data);
        if (++s_retry <= WIFI_MAX_RETRY) {
            ESP_LOGW(TAG, "WiFi déconnecté (raison %d), tentative %d/%d", event->reason, s_retry, WIFI_MAX_RETRY);
            esp_wifi_connect();
        } else {
            ESP_LOGW(TAG, "Connexion WiFi impossible (raison %d)", event->reason);
            s_no_reconnect = true;
            xEventGroupSetBits(s_wifi_events, WIFI_FAIL_BIT);
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *event = static_cast<const ip_event_got_ip_t *>(data);
        s_retry = 0;
        s_stream_has_ip = true;
        ESP_LOGI(TAG, "WiFi connecté, IP " IPSTR, IP2STR(&event->ip_info.ip));
        xEventGroupSetBits(s_wifi_events, WIFI_GOT_IP_BIT);
        esp_netif_sntp_start();   // SNTP request as soon as the network is available
    }
}

static void time_sync_cb(struct timeval *tv)
{
    const time_t now = tv->tv_sec;
    struct tm local;
    localtime_r(&now, &local);
    char text[32];
    strftime(text, sizeof(text), "%Y-%m-%d %H:%M:%S", &local);
    ESP_LOGI(TAG, "Heure synchronisée (SNTP) : %s", text);
}


void MyWifiInit(void)
{
    ESP_LOGI(TAG, "Initializing WiFi...");

    // NVS: initialised at the start of app_main (gauge settings read before the UI)

    // Time of day: local time zone, even without WiFi
    setenv("TZ", TIMEZONE, 1);
    tzset();

    // A failure leaves the WiFi disabled (s_wifi_lock stays null: every operation is refused) instead of restarting
    // the board. WiFi/IP events: event loop, independent of the driver initialisation. SNTP is started when the IP is
    // obtained (see wifi_event_handler).
    esp_sntp_config_t sntp_config = ESP_NETIF_SNTP_DEFAULT_CONFIG(SNTP_SERVER);
    sntp_config.start = false;
    sntp_config.sync_cb = time_sync_cb;
    esp_err_t err = esp_netif_init();
    if (err == ESP_OK) err = esp_event_loop_create_default();
    if (err == ESP_OK) err = esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, nullptr);
    if (err == ESP_OK) err = esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, nullptr);
    if (err == ESP_OK) err = esp_netif_sntp_init(&sntp_config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Initialisation du WiFi impossible (%s) : WiFi désactivé", esp_err_to_name(err));
        return;
    }

    networks_load();
    enabled_load();
    ESP_LOGI(TAG, "%d réseau(x) WiFi connu(s)", s_network_count);

    s_wifi_events = xEventGroupCreate();
    if (s_wifi_events == nullptr) return;
    s_wifi_lock = xSemaphoreCreateMutex();
    if (s_wifi_lock == nullptr) return;
    ESP_LOGI(TAG, "WiFi initialized");

    // No time sync at boot (user, 2026-12-13): with the Bluetooth up, esp_wifi_init failed for lack of internal SRAM
    // (32 KB free, largest block 31 KB) and took the low-water mark down to 12 KB. The time is synced whenever the
    // WiFi connects: Wi-Fi screen, console "wifi connect", web radio (SNTP started on each IP).
    ESP_LOGI(TAG, "Heure synchronisée à la prochaine connexion WiFi (écran Wi-Fi ou radio)");
}


// WiFi driver + station interface. Called with s_wifi_lock taken.
static esp_err_t wifi_driver_up(void)
{
    s_sta_netif = esp_netif_create_default_wifi_sta();
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    esp_err_t err = esp_wifi_init(&cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_wifi_init: %s (SRAM interne principale libre %u octets, plus grand bloc %u)",
                 esp_err_to_name(err), (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA));
        esp_netif_destroy_default_wifi(s_sta_netif);
        s_sta_netif = nullptr;
        return err;
    }

    // Migration (once): the network saved in NVS by the driver of older firmware is imported
    if (!s_migration_done) {
        s_migration_done = true;
        if (s_network_count == 0 && wifi_has_credentials()) {
            wifi_config_t old = {};
            esp_wifi_get_config(WIFI_IF_STA, &old);
            strlcpy(s_networks[0].ssid, reinterpret_cast<const char *>(old.sta.ssid), sizeof(s_networks[0].ssid));
            memcpy(s_networks[0].password, old.sta.password, sizeof(old.sta.password));
            s_networks[0].password[sizeof(old.sta.password)] = '\0';
            s_network_count = 1;
            networks_save();
            ESP_LOGI(TAG, "Réseau \"%s\" importé dans la liste des réseaux connus", s_networks[0].ssid);
        }
    }
    // The driver does not keep its configuration in NVS: the s_networks list is the reference
    esp_wifi_set_storage(WIFI_STORAGE_RAM);
    err = esp_wifi_set_mode(WIFI_MODE_STA);
    if (err == ESP_OK) err = esp_wifi_start();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to start WiFi: %s", esp_err_to_name(err));
        esp_wifi_deinit();
        esp_netif_destroy_default_wifi(s_sta_netif);
        s_sta_netif = nullptr;
    }
    return err;
}

// Radio stopped, driver released (gives its internal SRAM back). Called with s_wifi_lock taken.
static void wifi_driver_down(void)
{
    if (s_sta_netif == nullptr) return;
    s_no_reconnect = true;
    esp_wifi_stop();
    esp_wifi_deinit();
    esp_netif_destroy_default_wifi(s_sta_netif);
    s_sta_netif = nullptr;
    ESP_LOGI(TAG, "Pilote WiFi libéré (SRAM interne principale libre %u octets, plus grand bloc %u)",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA));
}


// Scan (radio already started). Returns the number of records copied into records.
static uint16_t wifi_scan(wifi_ap_record_t *records, uint16_t max_records)
{
    wifi_scan_config_t scan_config = {};
    scan_config.show_hidden = true;
    scan_config.scan_type = WIFI_SCAN_TYPE_ACTIVE;
    esp_err_t err = esp_wifi_scan_start(&scan_config, true);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "WiFi scan failed: %s", esp_err_to_name(err));
        return 0;
    }
    uint16_t n = max_records;
    if (esp_wifi_scan_get_ap_records(&n, records) != ESP_OK) n = 0;   // Also frees the driver's list
    return n;
}

// Radio on -> scan -> saved networks in range, strongest first (preferred first) -> SNTP -> radio off.
// Called with s_wifi_lock taken.
// SNTP time after the IP (request started by wifi_event_handler). lwIP only retries an unanswered request after
// SNTP_RECV_TIMEOUT + SNTP_RETRY_TIMEOUT (15 s + 15 s) plus a random start delay (up to 5 s): one lost packet or one
// pool.ntp.org server that does not answer made a single 30 s wait fail. Instead, WIFI_SYNC_ATTEMPTS waits sharing
// WIFI_SYNC_TIMEOUT_MS, each followed by a new request (new DNS lookup: often another server of the pool).
static esp_err_t sntp_wait_with_retries(void)
{
    esp_err_t err = ESP_ERR_TIMEOUT;
    for (int attempt = 1; attempt <= WIFI_SYNC_ATTEMPTS; attempt++) {
        err = esp_netif_sntp_sync_wait(pdMS_TO_TICKS(WIFI_SYNC_TIMEOUT_MS / WIFI_SYNC_ATTEMPTS));
        if (err == ESP_OK) break;
        if (attempt < WIFI_SYNC_ATTEMPTS) {
            ESP_LOGW(TAG, "Pas de réponse SNTP (essai %d/%d) : nouvelle requête", attempt, WIFI_SYNC_ATTEMPTS);
            esp_netif_sntp_start();
        }
    }
    return err;
}

// Driver up: scan, then the saved networks in range, strongest first ("preferred" first), until one gives an IP.
// ESP_OK: connected (driver left up). info (may be null): network, IP and RSSI of the connection.
static esp_err_t wifi_connect_best(int preferred, WifiConnectInfo *info)
{

    // Best RSSI of each saved network (-128 = not seen)
    int rssi[WIFI_MAX_NETWORKS];
    for (int i = 0; i < WIFI_MAX_NETWORKS; i++) rssi[i] = -128;
    wifi_ap_record_t *records = static_cast<wifi_ap_record_t *>(calloc(WIFI_SCAN_MAX_RECORDS, sizeof(wifi_ap_record_t)));
    if (records != nullptr) {
        const uint16_t n = wifi_scan(records, WIFI_SCAN_MAX_RECORDS);
        for (uint16_t r = 0; r < n; r++) {
            const int k = networks_find(reinterpret_cast<const char *>(records[r].ssid));
            if (k >= 0 && records[r].rssi > rssi[k]) rssi[k] = records[r].rssi;
        }
        free(records);
    }

    // Candidates: networks seen, by decreasing RSSI; the "preferred" network comes first if it is seen.
    // NOTE: a hidden network (SSID not broadcast) is never "seen", so it is never tried.
    int order[WIFI_MAX_NETWORKS];
    int count = 0;
    for (int i = 0; i < s_network_count; i++) {
        if (rssi[i] > -128) order[count++] = i;
    }
    for (int a = 0; a < count; a++) {
        for (int b = a + 1; b < count; b++) {
            const bool b_first = (order[b] == preferred) ||
                                 (order[a] != preferred && rssi[order[b]] > rssi[order[a]]);
            if (b_first) { const int t = order[a]; order[a] = order[b]; order[b] = t; }
        }
    }

    esp_err_t err = ESP_ERR_NOT_FOUND;
    if (count == 0) {
        ESP_LOGW(TAG, "Aucun réseau connu à portée (%d enregistré(s), voir wifi list)", s_network_count);
    }
    for (int c = 0; c < count; c++) {
        const WifiNetwork &net = s_networks[order[c]];
        wifi_config_t conf = {};
        strlcpy(reinterpret_cast<char *>(conf.sta.ssid), net.ssid, sizeof(conf.sta.ssid));
        // 64 bytes without '\0' are allowed (hexadecimal key): exact-length copy
        memcpy(conf.sta.password, net.password, strnlen(net.password, sizeof(conf.sta.password)));
        // Network saved with a password: WPA2 at least, so that a fake open access point with the same name is
        // refused (WPA3 networks are accepted)
        if (net.password[0] != '\0') conf.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;
        esp_wifi_set_config(WIFI_IF_STA, &conf);

        ESP_LOGI(TAG, "Connexion à \"%s\" (%d dBm)...", net.ssid, rssi[order[c]]);
        esp_netif_sntp_sync_wait(0);   // Clears a sync signal left by a previous session
        xEventGroupClearBits(s_wifi_events, WIFI_GOT_IP_BIT | WIFI_FAIL_BIT);
        s_retry = 0;
        s_no_reconnect = false;
        esp_wifi_connect();
        const EventBits_t bits = xEventGroupWaitBits(s_wifi_events, WIFI_GOT_IP_BIT | WIFI_FAIL_BIT,
                                                     pdFALSE, pdFALSE, pdMS_TO_TICKS(WIFI_CONNECT_TIMEOUT_MS));
        if (bits & WIFI_GOT_IP_BIT) {
            if (info != nullptr) {
                info->got_ip = true;
                strlcpy(info->ssid, net.ssid, sizeof(info->ssid));
                esp_netif_ip_info_t ip_info = {};
                if (esp_netif_get_ip_info(s_sta_netif, &ip_info) == ESP_OK) {
                    snprintf(info->ip, sizeof(info->ip), IPSTR, IP2STR(&ip_info.ip));
                }
                wifi_ap_record_t ap = {};
                info->rssi = (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) ? ap.rssi : rssi[order[c]];
            }
            err = ESP_OK;
            break;
        }
        ESP_LOGW(TAG, "Échec avec \"%s\", réseau suivant", net.ssid);
        s_no_reconnect = true;
        esp_wifi_disconnect();
        vTaskDelay(pdMS_TO_TICKS(200));   // Lets the DISCONNECTED event pass before the next network
        err = ESP_FAIL;
    }
    return err;
}

// info (may be null): network, IP and RSSI of the connection, read before the driver is released.
static esp_err_t wifi_sync(int preferred, WifiConnectInfo *info)
{
    if (info != nullptr) memset(info, 0, sizeof(*info));
    // Empty list: the driver is only started if the import of an older network has not been tried yet
    if (s_network_count == 0 && s_migration_done) {
        ESP_LOGW(TAG, "Aucun réseau WiFi enregistré : utilisez la commande wifi connect <ssid> <mot de passe>");
        return ESP_ERR_NOT_FOUND;
    }

    s_no_reconnect = true;
    esp_err_t err = wifi_driver_up();
    if (err != ESP_OK) return err;
    if (s_network_count == 0) {
        ESP_LOGW(TAG, "Aucun réseau WiFi enregistré : utilisez la commande wifi connect <ssid> <mot de passe>");
        wifi_driver_down();
        return ESP_ERR_NOT_FOUND;
    }
    err = wifi_connect_best(preferred, info);
    if (err == ESP_OK) err = sntp_wait_with_retries();

    wifi_driver_down();
    if (err != ESP_OK) ESP_LOGW(TAG, "Heure non synchronisée (%s)", esp_err_to_name(err));
    return err;
}


esp_err_t MyWifiSyncTime(void)
{
    if (!wifi_usable()) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(s_wifi_lock, portMAX_DELAY);
    const esp_err_t err = s_wifi_enabled ? wifi_sync(-1, nullptr) : ESP_ERR_INVALID_STATE;   // Switched off meanwhile?
    xSemaphoreGive(s_wifi_lock);
    return err;
}


esp_err_t MyWifiConnect(const char *ssid, const char *password, WifiConnectInfo *info)
{
    if (info != nullptr) memset(info, 0, sizeof(*info));
    if (!wifi_usable()) return ESP_ERR_INVALID_STATE;
    if (password == nullptr) password = "";
    if (ssid == nullptr || ssid[0] == '\0' || strlen(ssid) > 32 || strlen(password) > 64) return ESP_ERR_INVALID_ARG;

    // Adds the network (or updates its password), saves it, then tries it first. An empty password on a saved
    // network keeps the saved one (to make a saved network open: wifi forget, then wifi connect).
    xSemaphoreTake(s_wifi_lock, portMAX_DELAY);
    if (!s_wifi_enabled) {   // Switched off while waiting for the lock
        xSemaphoreGive(s_wifi_lock);
        return ESP_ERR_INVALID_STATE;
    }
    int index = networks_find(ssid);
    const bool keep_password = (index >= 0 && password[0] == '\0');
    if (index < 0) {
        if (s_network_count >= WIFI_MAX_NETWORKS) {
            xSemaphoreGive(s_wifi_lock);
            ESP_LOGE(TAG, "Liste pleine (%d réseaux) : supprimez-en un avec wifi forget", WIFI_MAX_NETWORKS);
            return ESP_ERR_NO_MEM;
        }
        index = s_network_count++;
        strlcpy(s_networks[index].ssid, ssid, sizeof(s_networks[index].ssid));
    }
    esp_err_t err = ESP_OK;
    if (!keep_password) {
        strlcpy(s_networks[index].password, password, sizeof(s_networks[index].password));
        err = networks_save();
    }
    if (err == ESP_OK) err = wifi_sync(index, info);
    xSemaphoreGive(s_wifi_lock);
    return err;
}


esp_err_t MyWifiForget(const char *ssid_or_number)
{
    if (s_wifi_lock == nullptr) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(s_wifi_lock, portMAX_DELAY);
    int index = networks_find(ssid_or_number);
    if (index < 0) {
        char *end = nullptr;
        const long number = strtol(ssid_or_number, &end, 10);   // Number shown by wifi list (1..n)
        if (end != ssid_or_number && *end == '\0' && number >= 1 && number <= s_network_count) index = (int)number - 1;
    }
    esp_err_t err = ESP_ERR_NOT_FOUND;
    if (index >= 0) {
        char ssid[33];
        printf("Réseau \"%s\" supprimé\r\n", console_safe_text(ssid, sizeof(ssid), s_networks[index].ssid));
        for (int i = index; i < s_network_count - 1; i++) s_networks[i] = s_networks[i + 1];
        s_network_count--;
        memset(&s_networks[s_network_count], 0, sizeof(WifiNetwork));
        err = networks_save();
    }
    xSemaphoreGive(s_wifi_lock);
    return err;
}


void MyWifiList(void)
{
    if (s_wifi_lock == nullptr) {
        printf("WiFi non initialisé\n");
        return;
    }
    xSemaphoreTake(s_wifi_lock, portMAX_DELAY);
    char title[48];
    snprintf(title, sizeof(title), "Réseaux WiFi enregistrés (%d/%d)", s_network_count, WIFI_MAX_NETWORKS);
    console_section(title);
    if (s_network_count == 0) console_row("--", "aucun ('wifi connect <ssid> [password]' pour en ajouter)");
    for (int i = 0; i < s_network_count; i++) {
        char number[8];
        snprintf(number, sizeof(number), "%d", i + 1);
        char ssid[33];
        console_safe_text(ssid, sizeof(ssid), s_networks[i].ssid);
        console_row(number, "%s (%s)", ssid, s_networks[i].password[0] ? "mot de passe" : "ouvert");
    }
    printf("\n");
    xSemaphoreGive(s_wifi_lock);
}


static void MyWifiScanList(void);

void MyWifiScan(void)
{
    if (s_wifi_lock == nullptr || s_wifi_stopped) {
        printf("WiFi non initialisé ou arrêté\n");
        return;
    }
    if (!s_wifi_enabled) {
        printf("WiFi désactivé (écran Wi-Fi)\n");
        return;
    }

    printf("Scan des réseaux WiFi...\n");

    // Radio on only during the scan, without connecting (s_no_reconnect stays true)
    xSemaphoreTake(s_wifi_lock, portMAX_DELAY);
    if (wifi_driver_up() == ESP_OK) {
        MyWifiScanList();
        wifi_driver_down();
    }
    xSemaphoreGive(s_wifi_lock);
}


static void MyWifiScanList(void)
{
    esp_err_t err;

    // Every network on every channel, hidden ones included
    wifi_scan_config_t scan_config = {};
        scan_config.ssid = nullptr;
        scan_config.bssid = nullptr;
        scan_config.channel = 0;
        scan_config.show_hidden = true;
        scan_config.scan_type = WIFI_SCAN_TYPE_ACTIVE;

    // Starts the scan and waits for it to complete
    err = esp_wifi_scan_start(&scan_config, true);

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "WiFi scan failed: %s",
                 esp_err_to_name(err));
        return;
    }

    uint16_t number = 0;

    err = esp_wifi_scan_get_ap_num(&number);

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to get AP count: %s",
                 esp_err_to_name(err));
        return;
    }

    if (number == 0) {
        ESP_LOGI(TAG, "No networks found.");
        return;
    }

    wifi_ap_record_t *records =
        static_cast<wifi_ap_record_t *>(
            calloc(number, sizeof(wifi_ap_record_t))
        );

    if (records == nullptr) {
        ESP_LOGE(TAG, "Failed to allocate memory for AP records");
        return;
    }

    uint16_t max_records = number;

    err = esp_wifi_scan_get_ap_records(&max_records, records);

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to get AP records: %s",
                 esp_err_to_name(err));

        free(records);
        return;
    }

    // Results, strongest first (order given by the driver)
    char title[40];
    snprintf(title, sizeof(title), "Réseaux WiFi à portée (%u)", (unsigned)max_records);
    console_section(title);
    for (uint16_t i = 0; i < max_records; i++) {
        // SSID received over the air: control characters (terminal escape sequences) replaced before printing
        const char *ssid = reinterpret_cast<const char *>(records[i].ssid);
        char shown[33];
        console_safe_text(shown, sizeof(shown), ssid);
        console_row(ssid[0] ? shown : "(caché)", "%4d dBm  %s%s", records[i].rssi,
                    records[i].authmode == WIFI_AUTH_OPEN ? "ouvert  " : "sécurisé",
                    networks_find(ssid) >= 0 ? "  enregistré" : "");
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    printf("\n");

    free(records);
}


int MyWifiScanNetworks(WifiScanResult *out, int max)
{
    if (out == nullptr || max <= 0 || !wifi_usable()) return -1;
    wifi_ap_record_t *records = static_cast<wifi_ap_record_t *>(calloc(WIFI_SCAN_MAX_RECORDS, sizeof(wifi_ap_record_t)));
    if (records == nullptr) return -1;

    // Radio on only during the scan, without connecting (s_no_reconnect stays true)
    int count = -1;
    xSemaphoreTake(s_wifi_lock, portMAX_DELAY);
    if (s_wifi_enabled && wifi_driver_up() == ESP_OK) {
        const uint16_t n = wifi_scan(records, WIFI_SCAN_MAX_RECORDS);
        wifi_driver_down();
        // One entry per SSID (several access points of the same network: best RSSI), hidden networks skipped,
        // strongest first (insertion sort: at most 32 records)
        count = 0;
        for (uint16_t r = 0; r < n; r++) {
            const char *ssid = reinterpret_cast<const char *>(records[r].ssid);
            if (ssid[0] == '\0') continue;
            int k = 0;
            while (k < count && strcmp(out[k].ssid, ssid) != 0) k++;
            if (k < count) {
                if (records[r].rssi <= out[k].rssi) continue;
                for (; k < count - 1; k++) out[k] = out[k + 1];   // Removed, inserted again below at its new rank
                count--;
            } else if (count == max && records[r].rssi <= out[max - 1].rssi) {
                continue;
            }
            WifiScanResult item = {};
            strlcpy(item.ssid, ssid, sizeof(item.ssid));
            item.rssi = records[r].rssi;
            item.secured = (records[r].authmode != WIFI_AUTH_OPEN);
            item.saved = (networks_find(ssid) >= 0);
            int pos = (count < max) ? count++ : max - 1;
            while (pos > 0 && out[pos - 1].rssi < item.rssi) {
                out[pos] = out[pos - 1];
                pos--;
            }
            out[pos] = item;
        }
    }
    xSemaphoreGive(s_wifi_lock);
    free(records);
    return count;
}


void MyWifiSetEnabled(bool enabled)
{
    // Blocks new operations at once; one in progress ends normally. Does not wait for it (called from the LVGL task):
    // s_wifi_lock is not taken, NVS has its own lock.
    s_wifi_enabled = enabled;
    nvs_handle_t nvs;
    esp_err_t err = nvs_open(WIFI_NVS_NAMESPACE, NVS_READWRITE, &nvs);
    if (err == ESP_OK) {
        err = nvs_set_u8(nvs, "enabled", enabled ? 1 : 0);
        if (err == ESP_OK) err = nvs_commit(nvs);
        nvs_close(nvs);
    }
    if (err != ESP_OK) ESP_LOGE(TAG, "Enregistrement du réglage WiFi en NVS : %s", esp_err_to_name(err));
    ESP_LOGI(TAG, "WiFi %s", enabled ? "activé" : "désactivé");
}


bool MyWifiIsEnabled(void)
{
    return s_wifi_enabled;
}


void MyWifiStop(void)
{
    s_wifi_stopped = true;                 // Blocks any new operation (even during MyWifiInit)
    if (s_wifi_lock == nullptr) return;    // WiFi not initialised yet: MyWifiSyncTime will refuse to start
    // Waits for an operation in progress (time sync at boot: 30 s max). The driver is released at the end of
    // every operation: nothing else to do.
    xSemaphoreTake(s_wifi_lock, portMAX_DELAY);
    wifi_driver_down();                    // Safety: no effect if the driver is already released
    xSemaphoreGive(s_wifi_lock);
    ESP_LOGI(TAG, "WiFi bloqué jusqu'au redémarrage");
}


// ============================================================================
// Web radio: WiFi kept connected while it plays
// ============================================================================

esp_err_t MyWifiStreamStart(WifiConnectInfo *info)
{
    if (info != nullptr) memset(info, 0, sizeof(*info));
    if (!wifi_usable()) return s_stream_active ? ESP_OK : ESP_ERR_INVALID_STATE;
    xSemaphoreTake(s_wifi_lock, portMAX_DELAY);
    esp_err_t err = s_wifi_enabled ? ESP_OK : ESP_ERR_INVALID_STATE;
    if (err == ESP_OK && s_network_count == 0 && s_migration_done) err = ESP_ERR_NOT_FOUND;
    if (err == ESP_OK) err = wifi_driver_up();
    if (err == ESP_OK) {
        s_stream_has_ip = false;
        err = s_network_count == 0 ? ESP_ERR_NOT_FOUND : wifi_connect_best(-1, info);
        if (err == ESP_OK) {
            // Throughput first (FLAC streams reach 1.4 Mb/s): no modem sleep between beacons
            esp_wifi_set_ps(WIFI_PS_NONE);
            s_stream_active = true;
            s_no_reconnect = false;
        } else {
            wifi_driver_down();
        }
    }
    xSemaphoreGive(s_wifi_lock);
    if (err != ESP_OK) ESP_LOGW(TAG, "Radio : pas de connexion WiFi (%s)", esp_err_to_name(err));
    return err;
}

void MyWifiStreamStop(void)
{
    if (s_wifi_lock == nullptr || !s_stream_active) return;
    xSemaphoreTake(s_wifi_lock, portMAX_DELAY);
    s_no_reconnect = true;
    s_stream_active = false;
    s_stream_has_ip = false;
    wifi_driver_down();
    xSemaphoreGive(s_wifi_lock);
}

bool MyWifiStreamConnected(void)
{
    return s_stream_active && s_stream_has_ip;
}

bool MyWifiStreamInfo(char *ssid, size_t ssid_size, int8_t *rssi)
{
    if (!MyWifiStreamConnected()) return false;
    wifi_ap_record_t ap = {};
    if (esp_wifi_sta_get_ap_info(&ap) != ESP_OK) return false;
    if (ssid != nullptr) strlcpy(ssid, reinterpret_cast<const char *>(ap.ssid), ssid_size);
    if (rssi != nullptr) *rssi = ap.rssi;
    return true;
}

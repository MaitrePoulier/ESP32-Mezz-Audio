#ifndef _WIFI_H_
#define _WIFI_H_

    #include <stdbool.h>
    #include <stdint.h>
    #include <stddef.h>
    #include "esp_err.h"

    // Network seen by MyWifiScanNetworks
    typedef struct {
        char ssid[33];      // '\0'-terminated, empty for a hidden network
        int8_t rssi;        // dBm
        bool secured;       // false: open network
        bool saved;         // In the list of saved networks
    } WifiScanResult;

    // Result of MyWifiConnect, read before the driver is released (the WiFi is not connected afterwards)
    typedef struct {
        bool got_ip;        // Connected to a network (time sync may still have failed)
        char ssid[33];      // Network used (the requested one, or another saved network if it was not in range)
        char ip[16];        // "a.b.c.d"
        int8_t rssi;        // dBm
    } WifiConnectInfo;

    // The WiFi driver (and its internal SRAM) only exists for the duration of each operation below.
    // While the WiFi is disabled (MyWifiSetEnabled(false), kept in NVS), every operation that uses the radio returns
    // ESP_ERR_INVALID_STATE.
    void MyWifiInit(void);      // NVS, network, events and SNTP; no time sync at boot (at each WiFi connection instead)
    esp_err_t MyWifiSyncTime(void); // Radio on -> scan -> saved networks in range (strongest first) -> SNTP time -> radio off
    void MyWifiScan(void);          // Lists the visible networks (marks the saved ones)
    // Visible networks into out (max entries), strongest first, one entry per SSID (hidden ones skipped). Returns the
    // count, or -1 if the WiFi is disabled, stopped or the scan failed.
    int MyWifiScanNetworks(WifiScanResult *out, int max);
    // Adds/updates the network (NVS, max 10), then syncs trying it first. An empty password on a saved network keeps
    // its saved password. info (may be NULL) receives the network, IP and RSSI of the connection.
    esp_err_t MyWifiConnect(const char *ssid, const char *password, WifiConnectInfo *info);
    esp_err_t MyWifiForget(const char *ssid_or_number);              // Deletes a network (SSID or number from wifi list)
    void MyWifiList(void);          // Prints the saved networks (without the passwords)
    void MyWifiStop(void);          // Radio stopped and WiFi blocked until the next restart (LVGL benchmark)
    void MyWifiSetEnabled(bool enabled);   // Wi-Fi screen switch: saved in NVS; an operation in progress ends normally
    bool MyWifiIsEnabled(void);

    // Web radio: driver up and connected to the best saved network in range, kept connected (reconnects by itself)
    // until MyWifiStreamStop. Meanwhile the other operations above return ESP_ERR_INVALID_STATE (or -1).
    esp_err_t MyWifiStreamStart(WifiConnectInfo *info);
    void MyWifiStreamStop(void);
    bool MyWifiStreamConnected(void);                       // Connected with an IP
    bool MyWifiStreamInfo(char *ssid, size_t ssid_size, int8_t *rssi);   // false: not connected

#endif

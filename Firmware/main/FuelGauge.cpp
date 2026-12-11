// MAX17055 battery fuel gauge (ModelGauge m5 EZ)
// References: MAX17055 Software Implementation Guide (UG6365 rev 2) and MAX17055 User Guide,
// in C:\Projects\ESP32-BaseBoard\Datasheets
#include "FuelGauge.h"
#include "esp_check.h"
#include "esp_log.h"
#include <math.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "FuelGauge";

// --- Hardware (ESP32-BaseBoard, PCB esp32-V2) ---
// U8 MAX17055 on I2C1, the bus of the CST3240 touch controller. 7-bit address 0x36 (User Guide: "0x6C (or 0x36 for
// 7 MSbit address)"). R24 = 10 mΩ between CSP (GNDREF, battery) and CSN (GND, system).
static constexpr uint16_t MAX17055_ADDRESS = 0x36;
static constexpr float RSENSE_OHM = 0.010f;

// --- Battery ---
// 2 x Power Portable SKU 18809 (18650 LiFePO4, 1500 mAh, 3.2 V, 2.5 V cut-off, 3.65 V end of charge) in parallel
// (datasheet_power_portable_18809.pdf). CN3158 charger: 3.63 V, RISET = 1.18 kΩ -> 1188 V / RISET = ~1 A, end of
// charge at 10 % of the constant current = 100 mA.
static constexpr uint16_t DESIGN_CAP = 6000;    // 3000 mAh, LSB 5 µVh / Rsense = 0.5 mAh with 10 mΩ
static constexpr uint16_t ICHG_TERM = 640;      // 100 mA, LSB 1.5625 µV / Rsense = 156.25 µA with 10 mΩ
// VEmpty: VE (bits 15..7, 10 mV) = 0 % at 2.50 V under load (cell cut-off voltage);
// VR (bits 6..0, 40 mV) = 3.00 V to re-arm the detection: a CHOICE, not in the cell datasheet.
static constexpr uint16_t VEMPTY = (250 << 7) | 75;
// ModelCFG: Refresh (bit 15) + ModelID = 6 (bits 7..4, LiFePO4); VChg (bit 10) = 0 since the charge is < 4.275 V.
// The User Guide recommends a characterisation by Maxim for LiFePO4: the EZ model % is approximate.
static constexpr uint16_t MODEL_CFG = 0x8000 | (6 << 4);

// Registers
enum : uint8_t {
    REG_STATUS = 0x00, REG_REPCAP = 0x05, REG_REPSOC = 0x06, REG_AGE = 0x07, REG_VCELL = 0x09, REG_CURRENT = 0x0A,
    REG_AVGCURRENT = 0x0B, REG_TTE = 0x11, REG_RCELL = 0x14, REG_CYCLES = 0x17, REG_MAXMINVOLT = 0x1B,
    REG_DESIGNCAP = 0x18, REG_ICHGTERM = 0x1E, REG_VEMPTY = 0x3A, REG_FSTAT = 0x3D,
    REG_DQACC = 0x45, REG_DPACC = 0x46, REG_QH = 0x4D, REG_COMMAND = 0x60, REG_HIBCFG = 0xBA, REG_MODELCFG = 0xDB,
};
static constexpr uint16_t STATUS_POR = 0x0002;
static constexpr uint16_t FSTAT_DNR = 0x0001;
static constexpr uint16_t MODELCFG_REFRESH = 0x8000;

static i2c_master_dev_handle_t s_dev = nullptr;

// 16-bit words, low byte first
static esp_err_t read_reg(uint8_t reg, uint16_t *value)
{
    uint8_t data[2];
    ESP_RETURN_ON_ERROR(i2c_master_transmit_receive(s_dev, &reg, 1, data, sizeof(data), 50), TAG, "lecture 0x%02X", reg);
    *value = (uint16_t)(data[0] | (data[1] << 8));
    return ESP_OK;
}

static esp_err_t write_reg(uint8_t reg, uint16_t value)
{
    const uint8_t data[3] = {reg, (uint8_t)(value & 0xFF), (uint8_t)(value >> 8)};
    return i2c_master_transmit(s_dev, data, sizeof(data), 50);
}

// Waits until (register & mask) == 0, in 10 ms steps
static esp_err_t wait_clear(uint8_t reg, uint16_t mask, uint32_t timeout_ms)
{
    for (uint32_t t = 0; t <= timeout_ms; t += 10) {
        uint16_t value;
        ESP_RETURN_ON_ERROR(read_reg(reg, &value), TAG, "attente 0x%02X", reg);
        if ((value & mask) == 0) return ESP_OK;
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    return ESP_ERR_TIMEOUT;
}

// Software Implementation Guide, steps 1 to 4 with option 3.1 EZ Config
static esp_err_t configure(void)
{
    uint16_t status;
    ESP_RETURN_ON_ERROR(read_reg(REG_STATUS, &status), TAG, "Status");
    if ((status & STATUS_POR) == 0) {
        // The configuration is kept while the battery powers the chip: the model is only reloaded if the firmware
        // parameters changed since (otherwise a new value would only apply after the battery is removed)
        uint16_t design_cap, ichg_term, vempty;
        ESP_RETURN_ON_ERROR(read_reg(REG_DESIGNCAP, &design_cap), TAG, "DesignCap");
        ESP_RETURN_ON_ERROR(read_reg(REG_ICHGTERM, &ichg_term), TAG, "IChgTerm");
        ESP_RETURN_ON_ERROR(read_reg(REG_VEMPTY, &vempty), TAG, "VEmpty");
        if (design_cap == DESIGN_CAP && ichg_term == ICHG_TERM && vempty == VEMPTY) {
            ESP_LOGI(TAG, "MAX17055 déjà configuré (pas de POR)");
            return ESP_OK;
        }
        ESP_LOGI(TAG, "Paramètres de batterie modifiés (DesignCap 0x%04X, IChgTerm 0x%04X, VEmpty 0x%04X) : rechargement",
                 design_cap, ichg_term, vempty);
    }

    // 2. End of the internal start-up (FStat.DNR)
    ESP_RETURN_ON_ERROR(wait_clear(REG_FSTAT, FSTAT_DNR, 1000), TAG, "FStat.DNR");

    // 3. Exit hibernation
    uint16_t hibcfg;
    ESP_RETURN_ON_ERROR(read_reg(REG_HIBCFG, &hibcfg), TAG, "HibCFG");
    ESP_RETURN_ON_ERROR(write_reg(REG_COMMAND, 0x0090), TAG, "Command");
    ESP_RETURN_ON_ERROR(write_reg(REG_HIBCFG, 0x0000), TAG, "HibCFG");
    ESP_RETURN_ON_ERROR(write_reg(REG_COMMAND, 0x0000), TAG, "Command");

    // 3.1 EZ Config (charge voltage <= 4.275 V: dPAcc = dQAcc x 44138 / DesignCap)
    const uint16_t dqacc = DESIGN_CAP / 32;
    ESP_RETURN_ON_ERROR(write_reg(REG_DESIGNCAP, DESIGN_CAP), TAG, "DesignCap");
    ESP_RETURN_ON_ERROR(write_reg(REG_DQACC, dqacc), TAG, "dQAcc");
    ESP_RETURN_ON_ERROR(write_reg(REG_ICHGTERM, ICHG_TERM), TAG, "IChgTerm");
    ESP_RETURN_ON_ERROR(write_reg(REG_VEMPTY, VEMPTY), TAG, "VEmpty");
    ESP_RETURN_ON_ERROR(write_reg(REG_DPACC, (uint16_t)((uint32_t)dqacc * 44138 / DESIGN_CAP)), TAG, "dPAcc");
    ESP_RETURN_ON_ERROR(write_reg(REG_MODELCFG, MODEL_CFG), TAG, "ModelCFG");
    ESP_RETURN_ON_ERROR(wait_clear(REG_MODELCFG, MODELCFG_REFRESH, 1000), TAG, "ModelCFG.Refresh");

    ESP_RETURN_ON_ERROR(write_reg(REG_HIBCFG, hibcfg), TAG, "HibCFG");

    // 4. POR cleared (written then checked, the chip also updates the register)
    for (int attempt = 0; attempt < 3; attempt++) {
        ESP_RETURN_ON_ERROR(read_reg(REG_STATUS, &status), TAG, "Status");
        if ((status & STATUS_POR) == 0) break;
        ESP_RETURN_ON_ERROR(write_reg(REG_STATUS, status & ~STATUS_POR), TAG, "Status");
        vTaskDelay(pdMS_TO_TICKS(1));
    }
    ESP_LOGI(TAG, "MAX17055 configuré (EZ Config LiFePO4, %u mAh)", DESIGN_CAP / 2);
    return ESP_OK;
}

esp_err_t FuelGauge_init(i2c_master_bus_handle_t bus)
{
    ESP_RETURN_ON_FALSE(bus != nullptr, ESP_ERR_INVALID_ARG, TAG, "bus I2C absent");
    if (s_dev == nullptr) {
        i2c_device_config_t device_config = {};
        device_config.dev_addr_length = I2C_ADDR_BIT_LEN_7;
        device_config.device_address = MAX17055_ADDRESS;
        device_config.scl_speed_hz = 400000;
        ESP_RETURN_ON_ERROR(i2c_master_bus_add_device(bus, &device_config, &s_dev), TAG, "ajout du MAX17055");
    }
    const esp_err_t err = configure();
    if (err != ESP_OK) ESP_LOGW(TAG, "MAX17055 non configuré : %s", esp_err_to_name(err));
    return err;
}

// QH (4Dh): raw coulomb counter, capacity unit (5 µVh / Rsense = 0.5 mAh with 10 mΩ). It integrates the current
// continuously: the difference between two reads gives the exact charge used in between.
esp_err_t FuelGauge_readQH(uint16_t *raw)
{
    ESP_RETURN_ON_FALSE(s_dev != nullptr && raw != nullptr, ESP_ERR_INVALID_STATE, TAG, "non initialisé");
    return read_reg(REG_QH, raw);
}

float FuelGauge_qhDelta_mAh(uint16_t from, uint16_t to)
{
    return (int16_t)(to - from) * 5.0e-6f / RSENSE_OHM * 1000.0f;   // 16-bit difference: wrap-around is harmless
}

esp_err_t FuelGauge_read(FuelGauge_t *out)
{
    ESP_RETURN_ON_FALSE(s_dev != nullptr && out != nullptr, ESP_ERR_INVALID_STATE, TAG, "non initialisé");

    // Software Implementation Guide 4.2: POR set again (battery removed and put back) -> reconfigure
    uint16_t status;
    ESP_RETURN_ON_ERROR(read_reg(REG_STATUS, &status), TAG, "Status");
    if (status & STATUS_POR) ESP_RETURN_ON_ERROR(configure(), TAG, "reconfiguration");

    uint16_t soc, vcell, current, avg_current, tte, rep_cap;
    ESP_RETURN_ON_ERROR(read_reg(REG_REPCAP, &rep_cap), TAG, "RepCap");
    ESP_RETURN_ON_ERROR(read_reg(REG_REPSOC, &soc), TAG, "RepSOC");
    ESP_RETURN_ON_ERROR(read_reg(REG_VCELL, &vcell), TAG, "VCell");
    ESP_RETURN_ON_ERROR(read_reg(REG_CURRENT, &current), TAG, "Current");
    ESP_RETURN_ON_ERROR(read_reg(REG_AVGCURRENT, &avg_current), TAG, "AvgCurrent");
    ESP_RETURN_ON_ERROR(read_reg(REG_TTE, &tte), TAG, "TTE");

    out->rep_cap_mAh = rep_cap * 5.0e-6f / RSENSE_OHM * 1000.0f;       // 5 µVh / Rsense (0.5 mAh with 10 mΩ)
    out->soc_percent = soc / 256.0f;                                   // 1/256 %
    out->voltage_V = vcell * 0.078125e-3f;                             // 78.125 µV
    out->current_mA = (int16_t)current * 1.5625e-6f / RSENSE_OHM * 1000.0f;   // 1.5625 µV / Rsense, signed
    // TTE: MAX17055 estimate (AvCap / AvgCurrent, User Guide), LSB 5.625 s. The guide does not say what it holds when
    // not discharging: only kept if the average current is a discharge (negative) and different from 0xFFFF.
    out->tte_s = ((int16_t)avg_current < 0 && tte != 0xFFFF) ? tte * 5.625f : -1.0f;
    return ESP_OK;
}

esp_err_t FuelGauge_readHealth(FuelGaugeHealth_t *out)
{
    ESP_RETURN_ON_FALSE(s_dev != nullptr && out != nullptr, ESP_ERR_INVALID_STATE, TAG, "non initialisé");
    uint16_t age, rcell, cycles, maxmin;
    ESP_RETURN_ON_ERROR(read_reg(REG_AGE, &age), TAG, "Age");
    ESP_RETURN_ON_ERROR(read_reg(REG_RCELL, &rcell), TAG, "RCell");
    ESP_RETURN_ON_ERROR(read_reg(REG_CYCLES, &cycles), TAG, "Cycles");
    ESP_RETURN_ON_ERROR(read_reg(REG_MAXMINVOLT, &maxmin), TAG, "MaxMinVolt");
    out->age_pct = age / 256.0f;                     // Percentage register: 1/256 %
    out->rcell_mohm = rcell * 1000.0f / 4096.0f;     // Resistance register: 1/4096 Ω
    out->cycles = cycles / 100.0f;                   // 1 % of a cycle per LSB
    out->vmax_V = (maxmin >> 8) * 0.020f;            // 20 mV per LSB, maximum in the high byte
    out->vmin_V = (maxmin & 0xFF) * 0.020f;          // ... minimum in the low byte
    return ESP_OK;
}

battery_state_t FuelGauge_state(const FuelGauge_t *battery)
{
    if (lroundf(battery->soc_percent) >= 100) return BATTERY_FULL;   // Same rounding as the displayed percentage
    return (battery->current_mA > 0) ? BATTERY_CHARGING : BATTERY_ON_BATTERY;
}

const char *FuelGauge_stateStr(battery_state_t state)
{
    switch (state) {
        case BATTERY_FULL:     return "Full";
        case BATTERY_CHARGING: return "Charging";
        default:               return "On battery";
    }
}

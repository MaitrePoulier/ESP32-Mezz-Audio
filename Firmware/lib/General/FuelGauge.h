#ifndef FUEL_GAUGE_H
    #define FUEL_GAUGE_H

    #include "esp_err.h"
    #include "driver/i2c_master.h"

    // MAX17055 (U8 of the ESP32-BaseBoard) on the touch I2C bus
    typedef struct {
        float soc_percent;   // RepSOC: remaining charge (%)
        float current_mA;    // Current: positive while charging, negative while discharging
        float voltage_V;     // VCell: cell voltage
        float rep_cap_mAh;   // RepCap: remaining capacity down to empty (mAh)
        float tte_s;         // MAX17055 TTE (5.6 s average current): time left (s), -1 when not discharging
    } FuelGauge_t;

    // Adds the MAX17055 to the bus and configures it (EZ Config, LiFePO4) if it has just been powered (POR bit)
    esp_err_t FuelGauge_init(i2c_master_bus_handle_t bus);

    // Reads the measurements; reconfigures the MAX17055 if it restarted (POR bit) since the initialisation
    esp_err_t FuelGauge_read(FuelGauge_t *out);

    // State shown everywhere (screens, console detail, CSV): FULL as soon as the rounded charge reaches 100 %,
    // plugged in or not; otherwise CHARGING if current flows into the battery, otherwise ON_BATTERY
    typedef enum { BATTERY_ON_BATTERY = 0, BATTERY_CHARGING, BATTERY_FULL } battery_state_t;
    battery_state_t FuelGauge_state(const FuelGauge_t *battery);
    const char *FuelGauge_stateStr(battery_state_t state);   // "On battery", "Charging", "Full"

    // Battery wear indicators. The two cells are in parallel: the MAX17055 sees the pair, not each cell. Age and RCell
    // are learned over full charge/discharge cycles (approximate with the EZ model for LiFePO4).
    typedef struct {
        float age_pct;      // Age: learned capacity (FullCapRep) / DesignCap, %
        float rcell_mohm;   // RCell: estimated internal resistance, mΩ
        float cycles;       // Cycles: full charge/discharge cycles counted
        float vmin_V;       // MaxMinVolt: lowest and highest cell voltage since the MAX17055 was last powered (POR);
        float vmax_V;       //   vmin_V < 2.5 V means a deep discharge happened
    } FuelGaugeHealth_t;
    esp_err_t FuelGauge_readHealth(FuelGaugeHealth_t *out);

    // Raw coulomb counter (QH) and charge between two reads, in mAh (negative = discharge, 0.5 mAh resolution)
    esp_err_t FuelGauge_readQH(uint16_t *raw);
    float FuelGauge_qhDelta_mAh(uint16_t from, uint16_t to);

#endif // FUEL_GAUGE_H

#ifndef _S3_H_
    #define _S3_H_

    #include <stddef.h>

    // Shown by the console command detail
    const char *ESP32_reset_reason_str(void);
    const char *ESP32_model_str(void);              // "ESP32-S31", "ESP32"...

    float ESP32_ReadTemp(void);   // °C, NAN if the internal sensor fails

#endif

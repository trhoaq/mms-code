#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_rom_sys.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "network_log.h"

#define ECHO_TIMEOUT_MS       30
#define PING_GAP_MS           60
#define GYRO_PERIOD_MS        50
#define I2C_TIMEOUT_MS        100

#define MPU6050_ADDR          0x68
#define MPU6050_PWR_MGMT_1    0x6B
#define MPU6050_WHO_AM_I      0x75
#define MPU6050_DEFAULT_ID    0x68
#define MPU6050_MODULE_ID     0x70  // WHO_AM_I observed on this board.
#define MPU6050_SMPLRT_DIV    0x19
#define MPU6050_ACCEL_XOUT_H  0x3B

typedef struct {
    int64_t rise_us, fall_us;
} echo_pulse_t;

typedef struct {
    gpio_num_t trig, echo;
    QueueHandle_t pulses;
    int64_t rise_us;  // Used only by this pin's ISR.
} ultrasonic_t;

static ultrasonic_t units[] = {
    {.trig = GPIO_NUM_42, .echo = GPIO_NUM_16},  // U1
    {.trig = GPIO_NUM_41, .echo = GPIO_NUM_17},  // U2
    {.trig = GPIO_NUM_40, .echo = GPIO_NUM_18},  // U3
};
#define UNIT_COUNT (sizeof(units) / sizeof(units[0]))

static void echo_edge_isr(void *arg)
{
    ultrasonic_t *unit = arg;
    int64_t now = esp_timer_get_time();
    if (gpio_get_level(unit->echo)) {
        unit->rise_us = now;
    } else if (unit->rise_us != 0) {
        echo_pulse_t pulse = {.rise_us = unit->rise_us, .fall_us = now};
        unit->rise_us = 0;
        BaseType_t woken = pdFALSE;
        xQueueOverwriteFromISR(unit->pulses, &pulse, &woken);
        if (woken) {
            portYIELD_FROM_ISR();
        }
    }
}

static void ultrasonic_init(void)
{
    ESP_ERROR_CHECK(gpio_install_isr_service(0));
    for (size_t i = 0; i < UNIT_COUNT; ++i) {
        ultrasonic_t *u = &units[i];
        u->pulses = xQueueCreate(1, sizeof(echo_pulse_t));
        ESP_ERROR_CHECK(u->pulses ? ESP_OK : ESP_ERR_NO_MEM);
        const gpio_config_t trig = {
            .pin_bit_mask = 1ULL << u->trig, .mode = GPIO_MODE_OUTPUT,
        };
        const gpio_config_t echo = {
            .pin_bit_mask = 1ULL << u->echo, .mode = GPIO_MODE_INPUT,
            .pull_down_en = GPIO_PULLDOWN_ENABLE, .intr_type = GPIO_INTR_ANYEDGE,
        };
        ESP_ERROR_CHECK(gpio_config(&trig));
        ESP_ERROR_CHECK(gpio_set_level(u->trig, 0));
        ESP_ERROR_CHECK(gpio_config(&echo));
        ESP_ERROR_CHECK(gpio_isr_handler_add(u->echo, echo_edge_isr, u));
    }
}

static bool ultrasonic_read_cm(const ultrasonic_t *u, float *cm)
{
    xQueueReset(u->pulses);
    if (gpio_get_level(u->echo)) {
        return false;  // ECHO must be idle before a new trigger.
    }
    int64_t start_us = esp_timer_get_time();
    gpio_set_level(u->trig, 1);
    esp_rom_delay_us(10);
    gpio_set_level(u->trig, 0);

    echo_pulse_t pulse;
    // Allow for tick rounding when waiting, but validate the actual edge times.
    if (xQueueReceive(u->pulses, &pulse, pdMS_TO_TICKS(ECHO_TIMEOUT_MS) + 1) != pdTRUE ||
        pulse.rise_us < start_us || pulse.fall_us > start_us + ECHO_TIMEOUT_MS * 1000 ||
        pulse.fall_us <= pulse.rise_us) {
        return false;
    }
    *cm = (pulse.fall_us - pulse.rise_us) / 58.0f;
    return true;
}

typedef struct {
    float gx, gy, gz;
} gyro_t;

static i2c_master_dev_handle_t mpu6050_bus_init(void)
{
    const i2c_master_bus_config_t bus_cfg = {
        .i2c_port = I2C_NUM_0, .sda_io_num = GPIO_NUM_1, .scl_io_num = GPIO_NUM_2,
        .clk_source = I2C_CLK_SRC_DEFAULT, .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    const i2c_device_config_t dev_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7, .device_address = MPU6050_ADDR,
        .scl_speed_hz = 400000,
    };
    i2c_master_bus_handle_t bus;
    i2c_master_dev_handle_t dev;
    ESP_ERROR_CHECK(i2c_new_master_bus(&bus_cfg, &bus));
    ESP_ERROR_CHECK(i2c_master_bus_add_device(bus, &dev_cfg, &dev));
    return dev;
}

static esp_err_t mpu6050_start(i2c_master_dev_handle_t dev)
{
    const uint8_t wake[] = {MPU6050_PWR_MGMT_1, 0x00};
    esp_err_t err = i2c_master_transmit(dev, wake, sizeof(wake), I2C_TIMEOUT_MS);
    if (err != ESP_OK) {
        return err;
    }
    vTaskDelay(pdMS_TO_TICKS(50));
    const uint8_t reg = MPU6050_WHO_AM_I;
    uint8_t id;
    err = i2c_master_transmit_receive(dev, &reg, 1, &id, 1, I2C_TIMEOUT_MS);
    if (err != ESP_OK) {
        return err;
    }
    if (id != MPU6050_DEFAULT_ID && id != MPU6050_MODULE_ID) {
        ESP_LOGW("MPU6050", "WHO_AM_I=0x%02X, expected 0x%02X or 0x%02X",
                 id, MPU6050_DEFAULT_ID, MPU6050_MODULE_ID);
        return ESP_ERR_INVALID_RESPONSE;
    }

    const uint8_t config[] = {
        MPU6050_SMPLRT_DIV,  // Start of four consecutive configuration registers.
        0x00,               // SMPLRT_DIV
        0x00,               // CONFIG
        0x00,               // GYRO_CONFIG: +/-250 deg/s, 131 LSB/(deg/s)
        0x00,               // ACCEL_CONFIG
    };
    return i2c_master_transmit(dev, config, sizeof(config), I2C_TIMEOUT_MS);
}

static float gyro_dps(const uint8_t *p)
{
    int16_t raw = (int16_t)(((uint16_t)p[0] << 8) | p[1]);
    return raw / 131.0f;
}

static esp_err_t mpu6050_read(i2c_master_dev_handle_t dev, gyro_t *gyro)
{
    const uint8_t reg = MPU6050_ACCEL_XOUT_H;
    uint8_t data[14];
    esp_err_t err = i2c_master_transmit_receive(dev, &reg, 1, data, sizeof(data), I2C_TIMEOUT_MS);
    if (err == ESP_OK) {
        gyro->gx = gyro_dps(&data[8]);
        gyro->gy = gyro_dps(&data[10]);
        gyro->gz = gyro_dps(&data[12]);
    }
    return err;
}

// Length-one queue: the monitor can peek at the latest complete XYZ sample.
static QueueHandle_t latest_gyro;

static void imu_task(void *arg)
{
    i2c_master_dev_handle_t dev = mpu6050_bus_init();
    for (;;) {
        esp_err_t err = mpu6050_start(dev);
        TickType_t next = xTaskGetTickCount();
        while (err == ESP_OK) {
            gyro_t gyro;
            err = mpu6050_read(dev, &gyro);
            if (err != ESP_OK) {
                break;
            }
            xQueueOverwrite(latest_gyro, &gyro);
            vTaskDelayUntil(&next, pdMS_TO_TICKS(GYRO_PERIOD_MS));
        }
        xQueueReset(latest_gyro);
        ESP_LOGW("MPU6050", "%s; retrying in 1 s", esp_err_to_name(err));
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

void app_main(void)
{
    network_log_init();
    ultrasonic_init();
    latest_gyro = xQueueCreate(1, sizeof(gyro_t));
    ESP_ERROR_CHECK(latest_gyro ? ESP_OK : ESP_ERR_NO_MEM);
    ESP_ERROR_CHECK(xTaskCreate(imu_task, "imu", 4096, NULL, 5, NULL) == pdPASS
                    ? ESP_OK : ESP_ERR_NO_MEM);

    for (;;) {
        char ranges[UNIT_COUNT][16] = {"NA", "NA", "NA"};
        for (size_t i = 0; i < UNIT_COUNT; ++i) {
            // Leave a quiet interval even between U3 and the next U1.
            vTaskDelay(pdMS_TO_TICKS(PING_GAP_MS) + 1);
            float cm;
            if (ultrasonic_read_cm(&units[i], &cm)) {
                snprintf(ranges[i], sizeof(ranges[i]), "%.1f cm", cm);
            }
        }

        char imu[80] = "NA";
        gyro_t gyro;
        if (xQueuePeek(latest_gyro, &gyro, 0) == pdTRUE) {
            snprintf(imu, sizeof(imu), "Gx=%.2f Gy=%.2f Gz=%.2f deg/s", gyro.gx, gyro.gy, gyro.gz);
        }
        network_log_printf("U1=%s | U2=%s | U3=%s | IMU: %s\n",
                           ranges[0], ranges[1], ranges[2], imu);
    }
}

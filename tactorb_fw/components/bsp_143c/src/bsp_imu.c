#include "bsp_imu.h"
#include "bsp_i2c.h"
#include "bsp_pins.h"

#include <math.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "nvs.h"
#include "nvs_flash.h"

static const char *TAG = "bsp_imu";

#define IMU_NVS_NS          "imu_cal"
#define IMU_NVS_KEY_BLOB    "cal_v1"
#define IMU_CAL_MAGIC       0x544F494DU /* "TOIM" */
#define IMU_CAL_SAMPLES     60

typedef struct {
    uint32_t magic;
    float acc_bx;
    float acc_by;
    float gyr_bx;
    float gyr_by;
    float gyr_bz;
} imu_cal_blob_t;

static i2c_master_dev_handle_t s_imu_dev = NULL;
static portMUX_TYPE s_imu_lock = portMUX_INITIALIZER_UNLOCKED;
static bsp_imu_data_t s_data = { .chip_name = "None" };
static imu_cal_blob_t s_cal = {0};

static volatile bool s_polling_en = false;
static volatile bool s_cal_req = false;
static volatile bool s_vib_blank = false;

static esp_err_t imu_read_regs(i2c_master_dev_handle_t dev, uint8_t reg, uint8_t *buf, size_t len)
{
    return i2c_master_transmit_receive(dev, &reg, 1, buf, len, 30);
}

static esp_err_t imu_write_reg(i2c_master_dev_handle_t dev, uint8_t reg, uint8_t val)
{
    uint8_t tx[2] = { reg, val };
    return i2c_master_transmit(dev, tx, sizeof(tx), 30);
}

static void imu_cal_load_nvs(void)
{
    nvs_handle_t h;
    if (nvs_open(IMU_NVS_NS, NVS_READONLY, &h) != ESP_OK) {
        return;
    }
    imu_cal_blob_t blob = {0};
    size_t sz = sizeof(blob);
    if (nvs_get_blob(h, IMU_NVS_KEY_BLOB, &blob, &sz) == ESP_OK &&
        sz == sizeof(blob) && blob.magic == IMU_CAL_MAGIC) {
        s_cal = blob;
        s_data.calibrated = true;
        ESP_LOGI(TAG, "Loaded NVS IMU cal: acc=(%+.3f,%+.3f)g gyr=(%+.2f,%+.2f,%+.2f)dps",
                 s_cal.acc_bx, s_cal.acc_by, s_cal.gyr_bx, s_cal.gyr_by, s_cal.gyr_bz);
    }
    nvs_close(h);
}

static void imu_cal_save_nvs(const imu_cal_blob_t *blob)
{
    nvs_handle_t h;
    if (nvs_open(IMU_NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        ESP_LOGW(TAG, "Failed to open NVS for IMU cal");
        return;
    }
    if (nvs_set_blob(h, IMU_NVS_KEY_BLOB, blob, sizeof(*blob)) == ESP_OK) {
        nvs_commit(h);
        ESP_LOGI(TAG, "Saved NVS IMU cal: acc=(%+.3f,%+.3f)g gyr=(%+.2f,%+.2f,%+.2f)dps",
                 blob->acc_bx, blob->acc_by, blob->gyr_bx, blob->gyr_by, blob->gyr_bz);
    }
    nvs_close(h);
}

/* LSM6DSV16X Hardware Double-Tap (Back-of-Orb Z-axis) registers & tuning */
#define LSM6DSV_REG_TAP_SRC             0x46
#define LSM6DSV_REG_FUNCTIONS_ENABLE    0x50
#define LSM6DSV_REG_TAP_CFG0            0x56
#define LSM6DSV_REG_TAP_CFG1            0x57
#define LSM6DSV_REG_TAP_CFG2            0x58
#define LSM6DSV_REG_TAP_THS_6D          0x59
#define LSM6DSV_REG_TAP_DUR             0x5A
#define LSM6DSV_REG_WAKE_UP_THS         0x5B

/* Z-axis tap threshold at +-4g FS: 1 LSB = 4g/32 = 0.125g -> 11 = 1.375g
 * (raised from 5/0.625g to reject desk set-downs, button clicks, and casual handling
 * while staying crisp for deliberate back-shell double-taps on a lightweight orb). */
#define IMU_BACK_TAP_THS_Z              11
/* TAP_DUR (0x5A) @ 480Hz: DUR=6 (400ms max gap) | QUIET=3 (25ms) | SHOCK=2 (33ms max pulse) */
#define IMU_BACK_TAP_DUR_REG            0x6E

static esp_err_t lsm6dsv16x_configure(i2c_master_dev_handle_t dev)
{
    /* CTRL3 (0x12): BDU=1 (bit6), IF_INC=1 (bit2) */
    ESP_RETURN_ON_ERROR(imu_write_reg(dev, 0x12, 0x44), TAG, "LSM CTRL3");
    /* CTRL1 (0x10): Accel 480Hz High-Performance (0x08) for crisp hardware double-tap */
    ESP_RETURN_ON_ERROR(imu_write_reg(dev, 0x10, 0x08), TAG, "LSM CTRL1");
    /* CTRL2 (0x11): Gyro 120Hz High-Performance */
    ESP_RETURN_ON_ERROR(imu_write_reg(dev, 0x11, 0x06), TAG, "LSM CTRL2");
    /* CTRL6 (0x15): LPF1_G_BW=2 (~28Hz cutoff) | FS_G=+-500 dps (0x02 -> 17.5 mdps/LSB) */
    ESP_RETURN_ON_ERROR(imu_write_reg(dev, 0x15, 0x22), TAG, "LSM CTRL6");
    /* CTRL7 (0x16): LPF1_G_EN=1 (bit0) -> hardware gyro low-pass filter enabled */
    ESP_RETURN_ON_ERROR(imu_write_reg(dev, 0x16, 0x01), TAG, "LSM CTRL7");
    /* CTRL8 (0x17): Accel FS = +-4g (0x01 -> 0.122 mg/LSB) */
    ESP_RETURN_ON_ERROR(imu_write_reg(dev, 0x17, 0x01), TAG, "LSM CTRL8");

    /* Hardware Z-axis Double-Tap engine (back-of-orb wake):
     * - FUNCTIONS_ENABLE (0x50): INTERRUPTS_ENABLE=1 (bit7)
     * - TAP_CFG0 (0x56): TAP_Z_EN=1 (bit1) | LIR=1 (bit0 latched until TAP_SRC read)
     * - TAP_THS_6D (0x59): TAP_THS_Z[4:0] = IMU_BACK_TAP_THS_Z
     * - TAP_DUR (0x5A): DUR=6 (~400ms max gap) | QUIET=3 (~25ms) | SHOCK=2 (~33ms crisp impulse)
     * - WAKE_UP_THS (0x5B): SINGLE_DOUBLE_TAP=1 (bit7) */
    ESP_RETURN_ON_ERROR(imu_write_reg(dev, LSM6DSV_REG_FUNCTIONS_ENABLE, 0x80), TAG, "LSM FUNC_EN");
    ESP_RETURN_ON_ERROR(imu_write_reg(dev, LSM6DSV_REG_TAP_CFG0, 0x03), TAG, "LSM TAP_CFG0");
    ESP_RETURN_ON_ERROR(imu_write_reg(dev, LSM6DSV_REG_TAP_CFG1, 0x1F), TAG, "LSM TAP_CFG1");
    ESP_RETURN_ON_ERROR(imu_write_reg(dev, LSM6DSV_REG_TAP_CFG2, 0x1F), TAG, "LSM TAP_CFG2");
    ESP_RETURN_ON_ERROR(imu_write_reg(dev, LSM6DSV_REG_TAP_THS_6D, IMU_BACK_TAP_THS_Z & 0x1F), TAG, "LSM TAP_THS_6D");
    ESP_RETURN_ON_ERROR(imu_write_reg(dev, LSM6DSV_REG_TAP_DUR, IMU_BACK_TAP_DUR_REG), TAG, "LSM TAP_DUR");
    ESP_RETURN_ON_ERROR(imu_write_reg(dev, LSM6DSV_REG_WAKE_UP_THS, 0x80), TAG, "LSM WAKE_UP_THS");

    /* Flush any stale boot tap latch */
    uint8_t dummy = 0;
    (void)imu_read_regs(dev, LSM6DSV_REG_TAP_SRC, &dummy, 1);
    return ESP_OK;
}

static esp_err_t lsm6ds_generic_configure(i2c_master_dev_handle_t dev)
{
    ESP_RETURN_ON_ERROR(imu_write_reg(dev, 0x12, 0x44), TAG, "LSM_GEN CTRL3_C");
    ESP_RETURN_ON_ERROR(imu_write_reg(dev, 0x10, 0x48), TAG, "LSM_GEN CTRL1_XL");
    ESP_RETURN_ON_ERROR(imu_write_reg(dev, 0x11, 0x44), TAG, "LSM_GEN CTRL2_G"); /* +-500dps */
    return ESP_OK;
}

static esp_err_t qmi8658_configure(i2c_master_dev_handle_t dev)
{
    ESP_RETURN_ON_ERROR(imu_write_reg(dev, 0x02, 0x40), TAG, "QMI CTRL1");
    ESP_RETURN_ON_ERROR(imu_write_reg(dev, 0x03, 0x16), TAG, "QMI CTRL2");
    ESP_RETURN_ON_ERROR(imu_write_reg(dev, 0x04, 0x56), TAG, "QMI CTRL3");
    ESP_RETURN_ON_ERROR(imu_write_reg(dev, 0x08, 0x03), TAG, "QMI CTRL7");
    return ESP_OK;
}

static bool imu_read_sample(float *ax, float *ay, float *az,
                            float *gx, float *gy, float *gz)
{
    uint8_t raw[12] = {0};

    if (s_data.type == BSP_IMU_TYPE_LSM6DSV16X || s_data.type == BSP_IMU_TYPE_LSM6DS_GENERIC) {
        if (imu_read_regs(s_imu_dev, 0x22, raw, 12) != ESP_OK) return false;
        int16_t rgx = (int16_t)((raw[1] << 8) | raw[0]);
        int16_t rgy = (int16_t)((raw[3] << 8) | raw[2]);
        int16_t rgz = (int16_t)((raw[5] << 8) | raw[4]);
        int16_t rax = (int16_t)((raw[7] << 8) | raw[6]);
        int16_t ray = (int16_t)((raw[9] << 8) | raw[8]);
        int16_t raz = (int16_t)((raw[11] << 8) | raw[10]);

        /* +-500 dps -> 17.5 mdps/LSB; +-4g -> 0.122 mg/LSB */
        *gx = (float)rgx * 0.0175f;
        *gy = (float)rgy * 0.0175f;
        *gz = (float)rgz * 0.0175f;
        *ax = (float)rax * 0.000122f;
        *ay = (float)ray * 0.000122f;
        *az = (float)raz * 0.000122f;
        return true;
    }

    if (s_data.type == BSP_IMU_TYPE_QMI8658) {
        if (imu_read_regs(s_imu_dev, 0x35, raw, 12) != ESP_OK) return false;
        int16_t rax = (int16_t)((raw[1] << 8) | raw[0]);
        int16_t ray = (int16_t)((raw[3] << 8) | raw[2]);
        int16_t raz = (int16_t)((raw[5] << 8) | raw[4]);
        int16_t rgx = (int16_t)((raw[7] << 8) | raw[6]);
        int16_t rgy = (int16_t)((raw[9] << 8) | raw[8]);
        int16_t rgz = (int16_t)((raw[11] << 8) | raw[10]);

        *ax = (float)rax / 8192.0f;
        *ay = (float)ray / 8192.0f;
        *az = (float)raz / 8192.0f;
        *gx = (float)rgx / 64.0f;
        *gy = (float)rgy / 64.0f;
        *gz = (float)rgz / 64.0f;
        return true;
    }

    return false;
}

static inline float apply_deadband(float v, float thresh)
{
    return (fabsf(v) < thresh) ? 0.0f : v;
}

static void imu_worker_task(void *arg)
{
    (void)arg;
    float pitch = 0.0f, roll = 0.0f;
    float filt_ax = 0.0f, filt_ay = 0.0f, filt_az = 1.0f;
    int64_t last_us = esp_timer_get_time();
    int64_t shake_hold_until_us = 0;
    int64_t tap_suppress_until_us = last_us + 1500000LL; /* Ignore boot settling taps */
    int64_t tap_cooldown_until_us = 0;

    /* ZUPT stationary counter & sustained handling motion counter */
    uint32_t still_frames = 0;
    uint8_t motion_hits = 0;

    /* Manual calibration accumulator */
    bool cal_active = false;
    int cal_cnt = 0;
    float sum_ax = 0, sum_ay = 0, sum_gx = 0, sum_gy = 0, sum_gz = 0;

    while (1) {
        if (!s_polling_en && !s_cal_req) {
            last_us = esp_timer_get_time();
            tap_suppress_until_us = last_us + 300000LL;
            still_frames = 0;
            motion_hits = 0;
            vTaskDelay(pdMS_TO_TICKS(40));
            continue;
        }
        /* Yield shared I2C bus while LRA haptic is firing so AW86927 never
         * contends with 66Hz IMU bursts or contaminates calibration. */
        if (s_vib_blank) {
            last_us = esp_timer_get_time();
            tap_suppress_until_us = last_us + 450000LL;
            still_frames = 0;
            motion_hits = 0;
            portENTER_CRITICAL(&s_imu_lock);
            s_data.shaking = (last_us < shake_hold_until_us);
            portEXIT_CRITICAL(&s_imu_lock);
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }
        if (!s_data.ready) {
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }

        if (s_cal_req && !cal_active) {
            s_cal_req = false;
            cal_active = true;
            cal_cnt = 0;
            sum_ax = sum_ay = sum_gx = sum_gy = sum_gz = 0.0f;
            portENTER_CRITICAL(&s_imu_lock);
            s_data.calibrating = true;
            portEXIT_CRITICAL(&s_imu_lock);
        }

        float raw_ax = 0, raw_ay = 0, raw_az = 0, raw_gx = 0, raw_gy = 0, raw_gz = 0;
        if (imu_read_sample(&raw_ax, &raw_ay, &raw_az, &raw_gx, &raw_gy, &raw_gz)) {
            /* Map raw IMU axes into screen-aligned frame (90-deg CCW verified on 1.43C):
             * +sx = screen right (3 o'clock), +sy = screen down (6 o'clock) */
            float sx  = raw_ax;
            float sy  = -raw_ay;
            float sz  = raw_az;
            float sgx = raw_gx;
            float sgy = -raw_gy;
            float sgz = raw_gz;

            if (cal_active) {
                float raw_g = sqrtf(sx * sx + sy * sy + sz * sz);
                bool cal_still = (fabsf(raw_g - 1.0f) < 0.08f) && (sz > 0.85f) &&
                                 (fabsf(sgx) < 12.0f) && (fabsf(sgy) < 12.0f) && (fabsf(sgz) < 12.0f);
                if (!cal_still) {
                    /* Reset accumulation if device moved/tilted during calibration */
                    cal_cnt = 0;
                    sum_ax = sum_ay = sum_gx = sum_gy = sum_gz = 0.0f;
                } else {
                    sum_ax += sx;
                    sum_ay += sy;
                    sum_gx += sgx;
                    sum_gy += sgy;
                    sum_gz += sgz;
                    cal_cnt++;
                }
                if (cal_cnt >= IMU_CAL_SAMPLES) {
                    imu_cal_blob_t nb = {
                        .magic  = IMU_CAL_MAGIC,
                        .acc_bx = sum_ax / (float)IMU_CAL_SAMPLES,
                        .acc_by = sum_ay / (float)IMU_CAL_SAMPLES,
                        .gyr_bx = sum_gx / (float)IMU_CAL_SAMPLES,
                        .gyr_by = sum_gy / (float)IMU_CAL_SAMPLES,
                        .gyr_bz = sum_gz / (float)IMU_CAL_SAMPLES,
                    };
                    if (fabsf(nb.acc_bx) < 0.25f && fabsf(nb.acc_by) < 0.25f) {
                        s_cal = nb;
                        imu_cal_save_nvs(&s_cal);
                        pitch = 0.0f;
                        roll = 0.0f;
                        filt_ax = 0.0f;
                        filt_ay = 0.0f;
                        portENTER_CRITICAL(&s_imu_lock);
                        s_data.calibrating = false;
                        s_data.calibrated = true;
                        portEXIT_CRITICAL(&s_imu_lock);
                    } else {
                        ESP_LOGW(TAG, "IMU calibration rejected (tilt too large: bx=%.3f by=%.3f)",
                                 nb.acc_bx, nb.acc_by);
                        portENTER_CRITICAL(&s_imu_lock);
                        s_data.calibrating = false;
                        portEXIT_CRITICAL(&s_imu_lock);
                    }
                    cal_active = false;
                }
            }

            /* Apply horizontal level/zero-g bias and gyro zero bias */
            float ax = sx - s_cal.acc_bx;
            float ay = sy - s_cal.acc_by;
            float az = sz;

            float gx_unclamped = sgx - s_cal.gyr_bx;
            float gy_unclamped = sgy - s_cal.gyr_by;
            float gz_unclamped = sgz - s_cal.gyr_bz;

            /* ZUPT stationary detection + online thermal gyro bias tracking */
            float g_norm = sqrtf(ax * ax + ay * ay + az * az);
            bool is_still = (!s_vib_blank) && (!cal_active) &&
                            (fabsf(g_norm - 1.0f) < 0.04f) &&
                            (fabsf(gx_unclamped) < 2.5f) &&
                            (fabsf(gy_unclamped) < 2.5f) &&
                            (fabsf(gz_unclamped) < 2.5f);
            if (is_still) {
                if (still_frames < 1000) still_frames++;
                if (still_frames > 25) { /* ~375ms continuous stillness */
                    s_cal.gyr_bx = 0.99f * s_cal.gyr_bx + 0.01f * sgx;
                    s_cal.gyr_by = 0.99f * s_cal.gyr_by + 0.01f * sgy;
                    s_cal.gyr_bz = 0.99f * s_cal.gyr_bz + 0.01f * sgz;
                }
            } else {
                still_frames = 0;
            }

            /* Micro-noise deadband on gyro (0.6 dps) */
            float gx = apply_deadband(sgx - s_cal.gyr_bx, 0.6f);
            float gy = apply_deadband(sgy - s_cal.gyr_by, 0.6f);
            float gz = apply_deadband(sgz - s_cal.gyr_bz, 0.6f);

            /* Smooth accel low-pass filter to remove MEMS jitter */
            filt_ax = 0.70f * filt_ax + 0.30f * ax;
            filt_ay = 0.70f * filt_ay + 0.30f * ay;
            filt_az = 0.70f * filt_az + 0.30f * az;

            int64_t now = esp_timer_get_time();
            float dt = (float)(now - last_us) * 1e-6f;
            if (dt <= 0.0f || dt > 0.2f) dt = 0.015f;
            last_us = now;

            float acc_roll  = atan2f(filt_ax, sqrtf(filt_ay * filt_ay + filt_az * filt_az)) * (180.0f / (float)M_PI);
            float acc_pitch = atan2f(filt_ay, sqrtf(filt_ax * filt_ax + filt_az * filt_az)) * (180.0f / (float)M_PI);

            /* Fast-converging complementary filter (88% gyro + 12% filtered gravity) */
            roll  = 0.88f * (roll  + gy * dt) + 0.12f * acc_roll;
            pitch = 0.88f * (pitch - gx * dt) + 0.12f * acc_pitch;

            /* Require a deliberate multi-frame high-G shake (>1.25g deviation),
             * not a single wrist turn or tap acceleration. */
            static uint8_t shake_hits = 0;
            if (!s_vib_blank && fabsf(g_norm - 1.0f) > 1.25f) {
                if (shake_hits < 10) shake_hits++;
                if (shake_hits >= 3) {
                    shake_hold_until_us = now + 500000LL;
                    tap_suppress_until_us = now + 800000LL;
                    shake_hits = 0;
                }
            } else if (shake_hits > 0) {
                shake_hits--;
            }

            /* Suppress back double-tap during sustained handling / wrist rotation / pocket jostling.
             * Requiring >= 3 consecutive frames (~45ms) > 130 dps avoids blocking brief tap torque. */
            float gyro_sum = fabsf(gx) + fabsf(gy) + fabsf(gz);
            if (!s_vib_blank && gyro_sum > 130.0f) {
                if (motion_hits < 10) motion_hits++;
                if (motion_hits >= 3) {
                    int64_t until = now + 450000LL;
                    if (until > tap_suppress_until_us) tap_suppress_until_us = until;
                }
            } else if (motion_hits > 0) {
                motion_hits--;
            }

            if (cal_active) {
                tap_suppress_until_us = now + 500000LL;
            }

            /* Hardware Z-axis back double-tap polling (LSM6DSV16X TAP_SRC 0x46, LIR=1).
             * Always read to flush motor/shake-induced latches immediately. */
            bool double_tap_fired = false;
            uint8_t tap_src = 0;
            if (s_data.type == BSP_IMU_TYPE_LSM6DSV16X && !s_vib_blank &&
                imu_read_regs(s_imu_dev, LSM6DSV_REG_TAP_SRC, &tap_src, 1) == ESP_OK) {
                if ((tap_src & 0x50U) == 0x50U && /* TAP_IA (bit6) | DOUBLE_TAP (bit4) */
                    !cal_active &&
                    now >= tap_suppress_until_us &&
                    now >= tap_cooldown_until_us &&
                    now >= shake_hold_until_us &&
                    filt_az > -0.25f) {
                    double_tap_fired = true;
                    tap_cooldown_until_us = now + 1100000LL;
                }
            }

            uint32_t tap_seq_log = 0;
            portENTER_CRITICAL(&s_imu_lock);
            s_data.ax = filt_ax;
            s_data.ay = filt_ay;
            s_data.az = filt_az;
            s_data.gx = gx;
            s_data.gy = gy;
            s_data.gz = gz;
            s_data.pitch = pitch;
            s_data.roll  = roll;
            s_data.g_norm = g_norm;
            if (s_data.face_down) {
                if (filt_az > -0.55f) s_data.face_down = false;
            } else {
                if (filt_az < -0.70f) s_data.face_down = true;
            }
            s_data.shaking = (now < shake_hold_until_us);
            s_data.stationary = (still_frames > 25);
            s_data.sample_count++;
            if (double_tap_fired) {
                s_data.double_tap_seq++;
                s_data.last_tap_src = tap_src;
                tap_seq_log = s_data.double_tap_seq;
            }
            portEXIT_CRITICAL(&s_imu_lock);

            if (double_tap_fired) {
                ESP_LOGI(TAG, "IMU back double-tap (TAP_SRC=0x%02X, seq=%lu, az=%.2f)",
                         tap_src, (unsigned long)tap_seq_log, filt_az);
            }
        }

        vTaskDelay(pdMS_TO_TICKS(15)); /* ~66Hz clean Core 0 polling */
    }
}

esp_err_t bsp_imu_init(void)
{
    if (s_data.ready) return ESP_OK;

    i2c_master_bus_handle_t bus = bsp_i2c_get_bus();
    ESP_RETURN_ON_FALSE(bus != NULL, ESP_ERR_INVALID_STATE, TAG, "I2C bus not ready");

    imu_cal_load_nvs();

    const uint8_t addrs[] = { 0x6B, 0x6A };
    for (size_t i = 0; i < sizeof(addrs); i++) {
        uint8_t addr = addrs[i];
        if (i2c_master_probe(bus, addr, 30) != ESP_OK) {
            continue;
        }

        i2c_device_config_t dev_cfg = {
            .dev_addr_length = I2C_ADDR_BIT_LEN_7,
            .device_address = addr,
            .scl_speed_hz = BSP_I2C_FREQ_HZ,
        };
        i2c_master_dev_handle_t dev = NULL;
        if (i2c_master_bus_add_device(bus, &dev_cfg, &dev) != ESP_OK) {
            continue;
        }

        uint8_t id_0f = 0xFF, id_00 = 0xFF;
        esp_err_t e0f = imu_read_regs(dev, 0x0F, &id_0f, 1);
        esp_err_t e00 = imu_read_regs(dev, 0x00, &id_00, 1);
        ESP_LOGI(TAG, "Probe IMU 0x%02X: reg0x0F=0x%02X(%s) reg0x00=0x%02X(%s)",
                 addr, id_0f, esp_err_to_name(e0f), id_00, esp_err_to_name(e00));

        if (e0f == ESP_OK && id_0f == 0x70) {
            if (lsm6dsv16x_configure(dev) == ESP_OK) {
                s_imu_dev = dev;
                s_data.ready = true;
                s_data.type = BSP_IMU_TYPE_LSM6DSV16X;
                s_data.i2c_addr = addr;
                s_data.who_am_i = id_0f;
                s_data.chip_name = "LSM6DSV16X";
                break;
            }
        } else if (e00 == ESP_OK && id_00 == 0x05) {
            if (qmi8658_configure(dev) == ESP_OK) {
                s_imu_dev = dev;
                s_data.ready = true;
                s_data.type = BSP_IMU_TYPE_QMI8658;
                s_data.i2c_addr = addr;
                s_data.who_am_i = id_00;
                s_data.chip_name = "QMI8658";
                break;
            }
        } else if (e0f == ESP_OK && (id_0f == 0x6C || id_0f == 0x69 || id_0f == 0x6A)) {
            if (lsm6ds_generic_configure(dev) == ESP_OK) {
                s_imu_dev = dev;
                s_data.ready = true;
                s_data.type = BSP_IMU_TYPE_LSM6DS_GENERIC;
                s_data.i2c_addr = addr;
                s_data.who_am_i = id_0f;
                s_data.chip_name = "LSM6DSx";
                break;
            }
        }

        i2c_master_bus_rm_device(dev);
    }

    if (!s_data.ready) {
        ESP_LOGW(TAG, "No 6-axis IMU found at 0x6A/0x6B");
        return ESP_ERR_NOT_FOUND;
    }

    BaseType_t ok = xTaskCreatePinnedToCore(imu_worker_task, "imu_task",
                                            4096, NULL, 4, NULL, 0);
    ESP_RETURN_ON_FALSE(ok == pdPASS, ESP_ERR_NO_MEM, TAG, "Create imu_task failed");

    ESP_LOGI(TAG, "IMU ready: %s @ 0x%02X (WHO_AM_I=0x%02X, LPF1=ON, +-500dps, NVS cal=%s)",
             s_data.chip_name, s_data.i2c_addr, s_data.who_am_i,
             s_data.calibrated ? "YES" : "NO");
    return ESP_OK;
}

void bsp_imu_set_polling(bool enable)
{
    s_polling_en = enable;
}

void bsp_imu_start_calibrate(void)
{
    if (s_data.ready) {
        s_cal_req = true;
    }
}

void bsp_imu_set_vibration_blanking(bool active)
{
    s_vib_blank = active;
}

void bsp_imu_get_data(bsp_imu_data_t *out)
{
    if (!out) return;
    portENTER_CRITICAL(&s_imu_lock);
    *out = s_data;
    portEXIT_CRITICAL(&s_imu_lock);
}

bool bsp_imu_is_ready(void)
{
    return s_data.ready;
}

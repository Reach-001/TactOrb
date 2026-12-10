#include "bsp_nfc.h"
#include "bsp_audio.h"
#include "bsp_i2c.h"
#include "bsp_ioexp.h"
#include "bsp_pins.h"

#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "driver/gpio.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_timer.h"

static const char *TAG = "bsp_nfc";

/* Optional PN7160 IRQ connected to 1.43C spare RXD pad (GPIO44) */
#define NFC_IRQ_GPIO        GPIO_NUM_44

static i2c_master_dev_handle_t s_pn_dev = NULL;
static portMUX_TYPE s_nfc_lock = portMUX_INITIALIZER_UNLOCKED;
static bsp_nfc_status_t s_st = {
    .mode = BSP_NFC_MODE_CARD1,
    .state = BSP_NFC_STATE_PASSIVE,
    .status_msg = "Passive CUID Card 1",
};
static volatile bsp_nfc_mode_t s_req_mode = BSP_NFC_MODE_CARD1;
static volatile bool s_mode_dirty = false;
static bool s_inited = false;

static void nfc_set_msg(bsp_nfc_state_t st, const char *msg)
{
    portENTER_CRITICAL(&s_nfc_lock);
    s_st.state = st;
    snprintf(s_st.status_msg, sizeof(s_st.status_msg), "%s", msg);
    portEXIT_CRITICAL(&s_nfc_lock);
}

/* Send raw NCI command frame over I2C to PN7160 (0x28) */
static esp_err_t pn7160_nci_send(const uint8_t *cmd, size_t len)
{
    if (!s_pn_dev) return ESP_ERR_INVALID_STATE;
    return i2c_master_transmit(s_pn_dev, cmd, len, 60);
}

/* Receive one NCI packet over I2C (works both with GPIO44 IRQ and pure I2C polling!) */
static bool pn7160_nci_recv(uint8_t *buf, size_t max_len, size_t *out_len, uint32_t timeout_ms)
{
    if (!s_pn_dev || max_len < 4) return false;
    int64_t deadline = esp_timer_get_time() + (int64_t)timeout_ms * 1000LL;

    while (esp_timer_get_time() < deadline) {
        if (gpio_get_level(NFC_IRQ_GPIO) == 1) {
            s_st.irq_pin_seen_high = true;
        }

        uint8_t hdr[3] = {0};
        if (i2c_master_receive(s_pn_dev, hdr, 3, 25) == ESP_OK) {
            /* Valid NCI Response (0x4x) or Notification (0x6x) */
            uint8_t mt = hdr[0] & 0xE0;
            uint8_t plen = hdr[2];
            if ((mt == 0x40 || mt == 0x60) && (size_t)(3 + plen) <= max_len) {
                if (plen == 0) {
                    memcpy(buf, hdr, 3);
                    *out_len = 3;
                    ESP_LOGI(TAG, "NCI RX(3): %02X %02X %02X", buf[0], buf[1], buf[2]);
                    return true;
                }
                if (i2c_master_receive(s_pn_dev, buf + 3, plen, 40) == ESP_OK) {
                    memcpy(buf, hdr, 3);
                    *out_len = (size_t)(3 + plen);
                    ESP_LOGI(TAG, "NCI RX(%u): %02X %02X %02X | %02X %02X %02X %02X",
                             (unsigned)*out_len, buf[0], buf[1], buf[2],
                             plen > 0 ? buf[3] : 0, plen > 1 ? buf[4] : 0,
                             plen > 2 ? buf[5] : 0, plen > 3 ? buf[6] : 0);
                    return true;
                }
            }
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    return false;
}

static bool pn7160_transceive(const uint8_t *cmd, size_t cmd_len,
                              uint8_t *rsp, size_t rsp_max, size_t *rsp_len,
                              uint8_t exp_b0, uint8_t exp_b1)
{
    if (pn7160_nci_send(cmd, cmd_len) != ESP_OK) {
        return false;
    }
    vTaskDelay(pdMS_TO_TICKS(8));
    for (int tries = 0; tries < 4; tries++) {
        size_t n = 0;
        if (!pn7160_nci_recv(rsp, rsp_max, &n, 450)) {
            return false;
        }
        if (n >= 3 && rsp[0] == exp_b0 && rsp[1] == exp_b1) {
            if (rsp_len) *rsp_len = n;
            return true;
        }
    }
    return false;
}

static const char *decode_sak_card_type(uint8_t sak)
{
    if (sak == 0x00) return "NTAG / Ultralight";
    if (sak == 0x08) return "MIFARE Classic 1K";
    if (sak == 0x09) return "MIFARE Mini";
    if (sak == 0x18) return "MIFARE Classic 4K";
    if (sak == 0x20) return "ISO-DEP / CPU Card";
    if (sak == 0x28) return "MIFARE 1K + CPU";
    if (sak == 0x38) return "MIFARE 4K + CPU";
    if (sak & 0x20)  return "ISO14443-4 SmartCard";
    return "ISO14443-A Tag";
}

static void parse_rf_activated_ntf(const uint8_t *p, size_t len)
{
    if (len < 10) return;
    uint8_t tech_mode = p[6];
    uint8_t param_len = p[9];
    const uint8_t *tp = &p[10];

    bsp_nfc_status_t snap;
    portENTER_CRITICAL(&s_nfc_lock);
    snap = s_st;
    portEXIT_CRITICAL(&s_nfc_lock);

    snap.card_present = true;
    snap.detect_count++;
    snap.uid_len = 0;
    snap.atqa[0] = snap.atqa[1] = 0;
    snap.sak = 0;

    if (tech_mode == 0x00 && (size_t)(10 + param_len) <= len && param_len >= 4) {
        /* NFC-A Passive Poll */
        snprintf(snap.tech_name, sizeof(snap.tech_name), "NFC-A (14443A)");
        snap.atqa[0] = tp[0];
        snap.atqa[1] = tp[1];
        uint8_t ulen = tp[2];
        if (ulen > sizeof(snap.uid)) ulen = sizeof(snap.uid);
        if ((size_t)(3 + ulen) <= param_len) {
            memcpy(snap.uid, &tp[3], ulen);
            snap.uid_len = ulen;
            if ((size_t)(4 + ulen) < param_len && tp[3 + ulen] >= 1) {
                snap.sak = tp[4 + ulen];
            }
        }
        snprintf(snap.card_type, sizeof(snap.card_type), "%s", decode_sak_card_type(snap.sak));
    } else if (tech_mode == 0x01 && (size_t)(10 + param_len) <= len && param_len >= 5) {
        /* NFC-B Passive Poll: SENSB_RES len + 0x50 + 4-byte PUPI */
        snprintf(snap.tech_name, sizeof(snap.tech_name), "NFC-B (14443B)");
        if (tp[0] >= 5 && param_len >= 6) {
            memcpy(snap.uid, &tp[2], 4);
            snap.uid_len = 4;
        }
        snprintf(snap.card_type, sizeof(snap.card_type), "Type-B / ID Card");
    } else if (tech_mode == 0x02 && (size_t)(10 + param_len) <= len && param_len >= 10) {
        /* NFC-F (FeliCa) */
        snprintf(snap.tech_name, sizeof(snap.tech_name), "NFC-F (FeliCa)");
        memcpy(snap.uid, &tp[2], 8);
        snap.uid_len = 8;
        snprintf(snap.card_type, sizeof(snap.card_type), "FeliCa Card");
    } else if (tech_mode == 0x06 && (size_t)(10 + param_len) <= len && param_len >= 10) {
        /* NFC-V (ISO15693) */
        snprintf(snap.tech_name, sizeof(snap.tech_name), "NFC-V (15693)");
        memcpy(snap.uid, &tp[2], 8);
        snap.uid_len = 8;
        snprintf(snap.card_type, sizeof(snap.card_type), "ISO15693 Tag");
    } else {
        snprintf(snap.tech_name, sizeof(snap.tech_name), "Tech 0x%02X", tech_mode);
        snprintf(snap.card_type, sizeof(snap.card_type), "NFC Target");
    }

    snap.state = BSP_NFC_STATE_CARD_FOUND;
    snprintf(snap.status_msg, sizeof(snap.status_msg), "Card Detected (#%lu)",
             (unsigned long)snap.detect_count);

    ESP_LOGI(TAG, "NFC CARD! %s | %s | UID(%u): %02X %02X %02X %02X | SAK=0x%02X",
             snap.tech_name, snap.card_type, (unsigned)snap.uid_len,
             snap.uid[0], snap.uid[1], snap.uid[2], snap.uid[3], snap.sak);

    portENTER_CRITICAL(&s_nfc_lock);
    s_st = snap;
    portEXIT_CRITICAL(&s_nfc_lock);

    /* Pleasant audio feedback on card tap */
    bsp_audio_play_chime_async();
}

static void log_hex_buf(const char *prefix, const uint8_t *buf, size_t len)
{
    char line[192];
    int pos = 0;
    for (size_t i = 0; i < len && pos < (int)sizeof(line) - 4; i++) {
        pos += snprintf(line + pos, sizeof(line) - (size_t)pos, "%02X ", buf[i]);
    }
    ESP_LOGI(TAG, "%s (%u): %s", prefix, (unsigned)len, line);
}

static bool pn7160_start_discovery(void)
{
    i2c_master_bus_handle_t bus = bsp_i2c_get_bus();
    if (!bus) return false;

    /* 1. Route RF switch to PN7160 (U11 CTRL=1 -> RFC-RF2=NFC_ACTIVE_RF!) and pulse VEN */
    bsp_ioexp_set_mask((1U << IOEXP_PIN_RF_SW1) | (1U << IOEXP_PIN_RF_SW2) | (1U << IOEXP_PIN_NFC_VEN),
                       (1U << IOEXP_PIN_RF_SW1)); /* SW1=1 (ACTIVE RF), SW2=0, VEN=0 first */
    vTaskDelay(pdMS_TO_TICKS(15));
    bsp_ioexp_set_pin(IOEXP_PIN_NFC_VEN, true);
    vTaskDelay(pdMS_TO_TICKS(35));

    /* Verify live physical pin readback on PI4IOE5V6408 (bit0=SW1, bit2=VEN) */
    bsp_ioexp_status_t io_chk;
    if (bsp_ioexp_read_status(&io_chk) == ESP_OK) {
        ESP_LOGI(TAG, "IOExp pin readback in ACTIVE: OUT=0x%02X IN=0x%02X (SW1_actual=%d VEN_actual=%d)",
                 io_chk.out_reg, io_chk.in_reg,
                 (io_chk.in_reg >> IOEXP_PIN_RF_SW1) & 1,
                 (io_chk.in_reg >> IOEXP_PIN_NFC_VEN) & 1);
    }

    /* 2. Probe PN7160 @ 0x28 */
    if (i2c_master_probe(bus, BSP_I2C_ADDR_PN7160, 50) != ESP_OK) {
        ESP_LOGW(TAG, "PN7160 not responding at 0x%02X after VEN=1! Check VBAT / VDD_UP",
                 BSP_I2C_ADDR_PN7160);
        portENTER_CRITICAL(&s_nfc_lock);
        s_st.pn7160_ack = false;
        portEXIT_CRITICAL(&s_nfc_lock);
        nfc_set_msg(BSP_NFC_STATE_NO_CHIP, "PN7160 0x28 NACK (Check VBAT/VDD_UP)");
        return false;
    }

    if (!s_pn_dev) {
        i2c_device_config_t cfg = {
            .dev_addr_length = I2C_ADDR_BIT_LEN_7,
            .device_address = BSP_I2C_ADDR_PN7160,
            .scl_speed_hz = BSP_I2C_FREQ_HZ,
        };
        if (i2c_master_bus_add_device(bus, &cfg, &s_pn_dev) != ESP_OK) {
            return false;
        }
    }

    portENTER_CRITICAL(&s_nfc_lock);
    s_st.pn7160_ack = true;
    s_st.self_test_done = false;
    s_st.txldo_status = 0xFF;
    s_st.txldo_val = 0;
    s_st.agc_status = 0xFF;
    s_st.agc_val = 0;
    memset(s_st.last_err_ntf, 0, sizeof(s_st.last_err_ntf));
    portEXIT_CRITICAL(&s_nfc_lock);
    ESP_LOGI(TAG, "PN7160 ACKed at 0x%02X!", BSP_I2C_ADDR_PN7160);

    uint8_t rsp[96] = {0};
    size_t rlen = 0;

    /* 3. NCI 2.0 CORE_RESET_CMD (Reset Config = 0x01) */
    const uint8_t cmd_reset[] = { 0x20, 0x00, 0x01, 0x01 };
    if (!pn7160_transceive(cmd_reset, sizeof(cmd_reset), rsp, sizeof(rsp), &rlen, 0x40, 0x00)) {
        ESP_LOGW(TAG, "PN7160 CORE_RESET_RSP timeout");
        nfc_set_msg(BSP_NFC_STATE_NCI_ERROR, "PN7160 ACK OK, CORE_RESET fail");
        return false;
    }

    /* Read CORE_RESET_NTF (0x60 0x00 ...) containing NCI version & FW version */
    if (pn7160_nci_recv(rsp, sizeof(rsp), &rlen, 150) && rlen >= 9 && rsp[0] == 0x60 && rsp[1] == 0x00) {
        portENTER_CRITICAL(&s_nfc_lock);
        s_st.nci_ver = rsp[5];
        if (rlen >= 12) {
            s_st.fw_ver[0] = rsp[rlen - 3];
            s_st.fw_ver[1] = rsp[rlen - 2];
            s_st.fw_ver[2] = rsp[rlen - 1];
        }
        portEXIT_CRITICAL(&s_nfc_lock);
        ESP_LOGI(TAG, "PN7160 CORE_RESET_NTF OK (NCI=0x%02X, FW=%02X.%02X.%02X)",
                 s_st.nci_ver, s_st.fw_ver[0], s_st.fw_ver[1], s_st.fw_ver[2]);
    }

    /* 4. NCI 2.0 CORE_INIT_CMD (Feature Enable = 0x00, 0x00) */
    const uint8_t cmd_init[] = { 0x20, 0x01, 0x02, 0x00, 0x00 };
    if (!pn7160_transceive(cmd_init, sizeof(cmd_init), rsp, sizeof(rsp), &rlen, 0x40, 0x01)) {
        ESP_LOGW(TAG, "PN7160 CORE_INIT_RSP failed");
        nfc_set_msg(BSP_NFC_STATE_NCI_ERROR, "PN7160 CORE_INIT fail");
        return false;
    }

    /* 5. NXP Proprietary Extensions Enable */
    const uint8_t cmd_nxp_ext[] = { 0x2F, 0x02, 0x00 };
    pn7160_transceive(cmd_nxp_ext, sizeof(cmd_nxp_ext), rsp, sizeof(rsp), &rlen, 0x4F, 0x02);

    /* 6. RF_DISCOVER_MAP_CMD: map T1T/T2T/T3T/ISO-DEP/MIFARE to Frame/ISO-DEP/NXP interfaces */
    const uint8_t cmd_map[] = {
        0x21, 0x00, 0x10, 0x05,
        0x01, 0x01, 0x01, /* T1T -> Frame */
        0x02, 0x01, 0x01, /* T2T -> Frame */
        0x03, 0x01, 0x01, /* T3T -> Frame */
        0x04, 0x01, 0x02, /* ISO-DEP -> ISO-DEP */
        0x80, 0x01, 0x80, /* MIFARE -> NXP MIFARE */
    };
    pn7160_transceive(cmd_map, sizeof(cmd_map), rsp, sizeof(rsp), &rlen, 0x41, 0x00);

    /* 7. RF_DISCOVER_CMD: Poll NFC-A, NFC-B, NFC-F, NFC-V */
    const uint8_t cmd_disc[] = {
        0x21, 0x03, 0x09, 0x04,
        0x00, 0x01, /* NFC-A Poll */
        0x01, 0x01, /* NFC-B Poll */
        0x02, 0x01, /* NFC-F Poll */
        0x06, 0x01, /* NFC-V Poll */
    };
    if (!pn7160_transceive(cmd_disc, sizeof(cmd_disc), rsp, sizeof(rsp), &rlen, 0x41, 0x03) ||
        (rlen >= 4 && rsp[3] != 0x00)) {
        ESP_LOGW(TAG, "PN7160 RF_DISCOVER failed (status=0x%02X)", rlen >= 4 ? rsp[3] : 0xFF);
        nfc_set_msg(BSP_NFC_STATE_NCI_ERROR, "PN7160 RF_DISCOVER fail");
        return false;
    }

    char msg[64];
    snprintf(msg, sizeof(msg), "PN7160 CFG1 Scan (FW %02X.%02X)",
             s_st.fw_ver[1], s_st.fw_ver[2]);
    nfc_set_msg(BSP_NFC_STATE_SCANNING, msg);
    ESP_LOGI(TAG, "%s", msg);
    return true;
}

static void apply_passive_mode(bsp_nfc_mode_t mode)
{
    /* Power down PN7160 FIRST before switching RF path! */
    bsp_ioexp_set_pin(IOEXP_PIN_NFC_VEN, false);
    vTaskDelay(pdMS_TO_TICKS(5));

    /* Standard PE42421 Table 4 polarity (both U11 & U10: CTRL=0 -> RF1, CTRL=1 -> RF2):
     *   CARD 1: SW1=0 (RF1=RF_SW_MID), SW2=0 (RF1=PAD_CUID1_A) -> OUT=0x00
     *   CARD 2: SW1=0 (RF1=RF_SW_MID), SW2=1 (RF2=PAD_CUID2_A) -> OUT=0x02 */
    uint8_t val = (mode == BSP_NFC_MODE_CARD2) ? (1U << IOEXP_PIN_RF_SW2) : 0x00;
    bsp_ioexp_set_mask((1U << IOEXP_PIN_RF_SW1) | (1U << IOEXP_PIN_RF_SW2), val);

    portENTER_CRITICAL(&s_nfc_lock);
    s_st.mode = mode;
    s_st.card_present = false;
    portEXIT_CRITICAL(&s_nfc_lock);

    if (mode == BSP_NFC_MODE_CARD1) {
        nfc_set_msg(BSP_NFC_STATE_PASSIVE, "CARD 1 Active (SW1=0, SW2=0, VEN=0)");
    } else {
        nfc_set_msg(BSP_NFC_STATE_PASSIVE, "CARD 2 Active (SW1=0, SW2=1, VEN=0)");
    }
    ESP_LOGI(TAG, "NFC switched to %s (OUT=0x%02X)",
             mode == BSP_NFC_MODE_CARD1 ? "CARD 1" : "CARD 2", val);
}

static void nfc_worker_task(void *arg)
{
    (void)arg;
    uint8_t ntf[128];
    bool discovery_running = false;
    int64_t reactivate_at_us = 0;

    while (1) {
        if (s_mode_dirty) {
            s_mode_dirty = false;
            bsp_nfc_mode_t m = s_req_mode;
            discovery_running = false;
            reactivate_at_us = 0;

            if (!bsp_ioexp_is_ready()) {
                nfc_set_msg(BSP_NFC_STATE_NO_CHIP, "PI4IOE5V6408 (0x44) not found");
                continue;
            }

            if (m == BSP_NFC_MODE_CARD1 || m == BSP_NFC_MODE_CARD2) {
                apply_passive_mode(m);
            } else {
                portENTER_CRITICAL(&s_nfc_lock);
                s_st.mode = BSP_NFC_MODE_ACTIVE;
                s_st.card_present = false;
                portEXIT_CRITICAL(&s_nfc_lock);
                nfc_set_msg(BSP_NFC_STATE_STARTING, "Waking PN7160 (SW1=1, VEN=1)...");
                discovery_running = pn7160_start_discovery();
            }
            continue;
        }

        if (discovery_running) {
            if (reactivate_at_us > 0 && esp_timer_get_time() >= reactivate_at_us) {
                reactivate_at_us = 0;
                /* Deactivate back to Discovery (0x03) so next card tap triggers immediately */
                const uint8_t cmd_deact[] = { 0x21, 0x06, 0x01, 0x03 };
                size_t rl = 0;
                pn7160_transceive(cmd_deact, sizeof(cmd_deact), ntf, sizeof(ntf), &rl, 0x41, 0x06);
                nfc_set_msg(BSP_NFC_STATE_SCANNING, "PN7160 Scanning... Tap card/phone");
            }

            size_t n = 0;
            if (pn7160_nci_recv(ntf, sizeof(ntf), &n, 60)) {
                if (n >= 10 && ntf[0] == 0x61 && ntf[1] == 0x05) {
                    /* RF_INTF_ACTIVATED_NTF */
                    parse_rf_activated_ntf(ntf, n);
                    reactivate_at_us = esp_timer_get_time() + 1400000LL; /* re-arm in 1.4s */
                } else {
                    log_hex_buf("NCI ASYNC NTF", ntf, n);
                    portENTER_CRITICAL(&s_nfc_lock);
                    for (size_t i = 0; i < 4 && i < n; i++) s_st.last_err_ntf[i] = ntf[i];
                    portEXIT_CRITICAL(&s_nfc_lock);
                }
            }
        } else {
            vTaskDelay(pdMS_TO_TICKS(40));
        }
    }
}

esp_err_t bsp_nfc_init(void)
{
    if (s_inited) return ESP_OK;

    /* Configure optional NFC_IRQ pin (GPIO44) as input */
    gpio_config_t irq_cfg = {
        .pin_bit_mask = 1ULL << NFC_IRQ_GPIO,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&irq_cfg);

    /* Safe low-power boot default: passive CARD 1 (PN7160 OFF) */
    s_req_mode = BSP_NFC_MODE_CARD1;
    s_mode_dirty = true;

    BaseType_t ok = xTaskCreatePinnedToCore(nfc_worker_task, "nfc_task",
                                            4096, NULL, 4, NULL, 0);
    ESP_RETURN_ON_FALSE(ok == pdPASS, ESP_ERR_NO_MEM, TAG, "Create nfc_task failed");

    s_inited = true;
    return ESP_OK;
}

esp_err_t bsp_nfc_set_mode(bsp_nfc_mode_t mode)
{
    if (!s_inited) return ESP_ERR_INVALID_STATE;
    s_req_mode = mode;
    s_mode_dirty = true;
    return ESP_OK;
}

void bsp_nfc_get_status(bsp_nfc_status_t *out)
{
    if (!out) return;
    portENTER_CRITICAL(&s_nfc_lock);
    *out = s_st;
    portEXIT_CRITICAL(&s_nfc_lock);
}

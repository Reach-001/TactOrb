#include "bsp_nfc.h"
#include "campus_key.h"
#include "campus_keys.h"
#include "bsp_audio.h"
#include "bsp_haptic.h"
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
#include "esp_heap_caps.h"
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
    .last_passive_mode = BSP_NFC_MODE_CARD1,
};
static volatile bsp_nfc_mode_t s_req_mode = BSP_NFC_MODE_CARD1;
static volatile bool s_mode_dirty = false;
static bool s_inited = false;
/* RF Interface of the last activated target (0x80 = NXP MIFARE). */
static uint8_t s_last_rf_intf = 0;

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
            /* Accept NCI Responses/Notifications (MT=2/3) and NCI Data packets
             * (MT=0, CID=0, RFU=0, non-empty payload). Data packets carry the
             * ISO-DEP APDUs in Card Emulation mode. */
            bool is_data = (mt == 0x00 && hdr[1] == 0x00 && plen > 0);
            if (((mt == 0x40 || mt == 0x60) || is_data) && (size_t)(3 + plen) <= max_len) {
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
    s_last_rf_intf = p[4]; /* RF Interface: 0x80 = NXP MIFARE */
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
    s_st.card_present = snap.card_present;
    s_st.detect_count = snap.detect_count;
    s_st.uid_len = snap.uid_len;
    memcpy(s_st.uid, snap.uid, sizeof(s_st.uid));
    s_st.atqa[0] = snap.atqa[0];
    s_st.atqa[1] = snap.atqa[1];
    s_st.sak = snap.sak;
    memcpy(s_st.tech_name, snap.tech_name, sizeof(s_st.tech_name));
    memcpy(s_st.card_type, snap.card_type, sizeof(s_st.card_type));
    s_st.state = snap.state;
    memcpy(s_st.status_msg, snap.status_msg, sizeof(s_st.status_msg));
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

/* ==================== MIFARE Classic sector dump ========================
 * PN7160 NCI proprietary MIFARE commands (UM11495 §7.1.4-7.1.9, ESPHome
 * pn71xx_mifare_classic.cpp, NXP forum PN7160 Classic read thread):
 *   TAG-CMD REQs/RSPs are carried as NCI DATA packets (Fig. 43: the payload
 *   is [REQ_ID/RSP_ID][params...], and an RSP appends a status byte AFTER
 *   the data field). They are NOT NCI control commands: sending
 *   MFC_Authenticate as a control CMD (2F 40 ...) is rejected with
 *   SYNTAX_ERROR (RSP 4F 00 01 05) - verified on this chip, both the 8-byte
 *   and the 12-byte (UID) control forms fail.
 *   MFC_AUTHENTICATE_REQ: data packet 00 00 09 40 <sector> <keysel> <key 6>
 *     keysel: Key A = 0x10 (KS_A 0x00 | EMBED 0x10), Key B = 0x90 (KS_B 0x80 | EMBED)
 *     RSP: data packet 00 00 02 40 <status> (0x00 = OK, 0x03 = wrong key)
 *     Param 1 is the SECTOR number (0-15), not a block number.
 *     The firmware auto-detects whether the chip wants the UID appended
 *     (13-byte payload: 00 00 0D 40 <sector> <keysel> <key 6> <uid 4>);
 *     NXP libnfc-nci sends a 12-byte auth command, UM11495 lists no UID.
 *     The form is latched only when an auth SUCCEEDS: a 0x03 from the
 *     no-UID form may mean the chip needs the UID, not that the key is
 *     wrong, so a failing key is tried with both forms until one works.
 *   READ: NCI data packet 00 00 03 10 30 <block>
 *     RSP: NCI data packet 00 00 12 <0x10> <16 bytes data> <status>
 *     (status is the LAST payload byte, per Fig. 43).
 * The campus key lives in campus_key.h (NOT in this file) and is NEVER
 * logged. The dump is READ-ONLY: it never writes to the card.
 * ------------------------------------------------------------------------- */

static const uint8_t s_mf_default_keys[][6] = {
    { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF },
    { 0xA0, 0xA1, 0xA2, 0xA3, 0xA4, 0xA5 },
    { 0xD3, 0xF7, 0xD3, 0xF7, 0xD3, 0xF7 },
    { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 },
};
static const char *s_mf_default_key_names[] = { "DEF-FF", "DEF-A0", "DEF-D3", "DEF-00" };

typedef enum { MF_AUTH_OK = 0, MF_AUTH_FAIL, MF_AUTH_NO_RSP } mf_auth_res_t;

/* -1 = unknown, 0 = no UID, 1 = UID after key, 2 = UID before key.
 * Latched ONLY when an auth actually succeeds (a 0x03 only proves the
 * key is wrong, not that the form is right). */
static int8_t s_mf_auth_use_uid = -1;

/* Try one auth form. form: 0 = no UID, 1 = UID after key, 2 = UID before
 * key. Returns the auth result. */
static mf_auth_res_t mf_auth_try_form(uint8_t sector, const uint8_t *key, bool key_b,
                                      const uint8_t *uid4, int form)
{
    /* MFC_Authenticate_REQ as an NCI DATA packet (UM11495 Fig. 43, Tab. 56):
     *   form 0: 00 00 09 40 <sector> <keysel> <key 6>
     *   form 1: 00 00 0D 40 <sector> <keysel> <key 6> <uid 4>
     *   form 2: 00 00 0D 40 <sector> <keysel> <uid 4> <key 6>
     * RSP is a data packet: 00 00 02 40 <status> (0x00 OK, 0x03 wrong key
     * or time-out during authentication). */
    uint8_t cmd[16];
    uint8_t paylen = (form == 0) ? 9 : 13; /* [0x40][sector][keysel][key6][uid4?] */
    cmd[0] = 0x00; cmd[1] = 0x00; cmd[2] = paylen;
    cmd[3] = 0x40;
    cmd[4] = sector;
    cmd[5] = (key_b ? 0x80 : 0x00) | 0x10;
    if (form == 2) {
        memcpy(&cmd[6], uid4, 4);
        memcpy(&cmd[10], key, 6);
    } else {
        memcpy(&cmd[6], key, 6);
        if (form == 1) memcpy(&cmd[12], uid4, 4);
    }
    if (pn7160_nci_send(cmd, 3 + paylen) != ESP_OK) return MF_AUTH_NO_RSP;
    vTaskDelay(pdMS_TO_TICKS(8));
    uint8_t rsp[32];
    for (int tries = 0; tries < 3; tries++) {
        size_t n = 0;
        if (!pn7160_nci_recv(rsp, sizeof(rsp), &n, 150)) continue;
        /* Skip interleaved notifications (e.g. credits 60 06 03 ...). */
        if (n >= 1 && (rsp[0] & 0xE0) == 0x60) continue;
        /* Data-packet RSP: 00 00 02 40 <status> */
        if (n >= 5 && rsp[0] == 0x00 && rsp[1] == 0x00 && rsp[3] == 0x40) {
            return (rsp[4] == 0x00) ? MF_AUTH_OK : MF_AUTH_FAIL;
        }
        /* Control RSP fallback (6F 40 01 <status>). */
        if (n >= 4 && rsp[0] == 0x6F && rsp[1] == 0x40) {
            return (rsp[3] == 0x00) ? MF_AUTH_OK : MF_AUTH_FAIL;
        }
        /* Any other packet is the answer to this REQ: log it (it never
         * contains the key) and stop waiting for this form. */
        if (n >= 4) {
            ESP_LOGW(TAG, "MF AUTH unexpected RSP: %02X %02X %02X %02X",
                     rsp[0], rsp[1], rsp[2], rsp[3]);
        }
        break;
    }
    return MF_AUTH_NO_RSP;
}

static mf_auth_res_t mf_auth_block(uint8_t sector, const uint8_t *key, bool key_b, const uint8_t *uid4)
{
    if (s_mf_auth_use_uid >= 0) {
        mf_auth_res_t r = mf_auth_try_form(sector, key, key_b, uid4, s_mf_auth_use_uid);
        if (r == MF_AUTH_FAIL) {
            /* Settle after a failed auth before the next attempt. */
            vTaskDelay(pdMS_TO_TICKS(15));
        }
        return r;
    }
    /* Form unknown: try no-UID, UID-after-key, UID-before-key in order.
     * Latch only on a real success. A short settle delay after a failed
     * auth lets the NFCC/card clear the Crypto1 state before the next
     * attempt (the PN7160 is timing-sensitive here). */
    static const char *form_names[3] = { "no UID", "UID after key", "UID before key" };
    for (int form = 0; form < 3; form++) {
        mf_auth_res_t r = mf_auth_try_form(sector, key, key_b, uid4, form);
        if (r == MF_AUTH_OK) {
            s_mf_auth_use_uid = (int8_t)form;
            ESP_LOGI(TAG, "MF AUTH form latched: %s", form_names[form]);
            return r;
        }
        if (r == MF_AUTH_FAIL) {
            /* Give the NFCC/card a moment to clear the failed-auth state. */
            vTaskDelay(pdMS_TO_TICKS(15));
        }
    }
    return MF_AUTH_FAIL;
}

static bool mf_read_block(uint8_t block, uint8_t *out16)
{
    uint8_t cmd[6] = { 0x00, 0x00, 0x03, 0x10, 0x30, block };
    if (pn7160_nci_send(cmd, sizeof(cmd)) != ESP_OK) return false;
    vTaskDelay(pdMS_TO_TICKS(8));
    int64_t deadline = esp_timer_get_time() + 400 * 1000LL;
    uint8_t rsp[64];
    while (esp_timer_get_time() < deadline) {
        size_t n = 0;
        if (!pn7160_nci_recv(rsp, sizeof(rsp), &n, 100)) continue;
        if (n >= 3 && rsp[0] == 0x00 && rsp[1] == 0x00) {
            uint8_t plen = rsp[2];
            if (n < (size_t)(3 + plen)) return false;
            const uint8_t *pl = &rsp[3];
            if (plen == 18 && pl[0] == 0x10) {
                /* Per UM11495 Fig. 43 the status byte is the LAST payload
                 * byte, after the data field: [0x10][16B data][status]. */
                if (pl[17] == 0x00) {
                    memcpy(out16, &pl[1], 16);
                    return true;
                }
                /* Defensive: also accept [0x10][status][16B data]. */
                if (pl[1] == 0x00) {
                    memcpy(out16, &pl[2], 16);
                    return true;
                }
                ESP_LOGW(TAG, "MF READ blk %u: status 0x%02X/0x%02X", block, pl[17], pl[1]);
                return false;
            }
            if (plen == 16) {
                memcpy(out16, pl, 16);
                return true;
            }
            ESP_LOGW(TAG, "MF READ blk %u: unexpected payload len %u", block, plen);
            return false;
        }
        /* Interleaved notification: keep waiting */
    }
    return false;
}

static bool mf_is_value_block(const uint8_t *b, int32_t *value_out, uint8_t *addr_out)
{
    /* Value block: [value LE][~value][value LE][addr][~addr][addr][~addr] */
    uint32_t v, v_inv, v2;
    memcpy(&v, b, 4);
    memcpy(&v_inv, b + 4, 4);
    memcpy(&v2, b + 8, 4);
    if (v != (uint32_t)~v_inv || v != v2) return false;
    if (b[12] != b[14] || b[13] != b[15] || b[12] != (uint8_t)~b[13]) return false;
    *value_out = (int32_t)v;
    *addr_out = b[12];
    return true;
}

static void mf_dump_card(void)
{
    bsp_nfc_status_t snap;
    bsp_nfc_get_status(&snap);
    ESP_LOGI(TAG, "MF DUMP start UID %02X %02X %02X %02X SAK=0x%02X",
             snap.uid[0], snap.uid[1], snap.uid[2], snap.uid[3], snap.sak);

    /* Settle after activation before the first MFC command: the PN7160
     * is timing-sensitive here (an NXP-forum PN7160 MIFARE read only
     * worked with a few-ms logging delay in the sequence). */
    vTaskDelay(pdMS_TO_TICKS(50));

    /* Try the card's own 28 keys first (as A and B), then the universal
     * key, then the 4 defaults. The 28 are tried in list order on every
     * sector, so their order does not matter. */
    const uint8_t *keys[33];
    const char *names[33];
    for (int i = 0; i < CAMPUS_KEYS_COUNT; i++) {
        keys[i] = CAMPUS_KEYS[i];
        names[i] = NULL; /* filled below as KEY01..KEY28 */
    }
    static const char *key_names[28] = {
        "KEY01", "KEY02", "KEY03", "KEY04", "KEY05", "KEY06", "KEY07", "KEY08",
        "KEY09", "KEY10", "KEY11", "KEY12", "KEY13", "KEY14", "KEY15", "KEY16",
        "KEY17", "KEY18", "KEY19", "KEY20", "KEY21", "KEY22", "KEY23", "KEY24",
        "KEY25", "KEY26", "KEY27", "KEY28",
    };
    for (int i = 0; i < CAMPUS_KEYS_COUNT; i++) names[i] = key_names[i];
    keys[28] = CAMPUS_KEY;                       names[28] = "CAMPUS";
    keys[29] = s_mf_default_keys[0];             names[29] = "DEF-FF";
    keys[30] = s_mf_default_keys[1];             names[30] = "DEF-A0";
    keys[31] = s_mf_default_keys[2];             names[31] = "DEF-D3";
    keys[32] = s_mf_default_keys[3];             names[32] = "DEF-00";
    const int nkeys = 33;

    int open_sectors = 0;
    int no_rsp_streak = 0;
    bool card_gone = false;

    for (int sector = 0; sector < 16 && !card_gone; sector++) {
        uint8_t first_block = (uint8_t)(sector * 4);
        bool authed = false;
        const char *used_name = NULL;
        bool used_b = false;
        for (int ki = 0; ki < nkeys && !authed; ki++) {
            for (int kb = 0; kb < 2 && !authed; kb++) {
                mf_auth_res_t r = mf_auth_block((uint8_t)sector, keys[ki], kb == 1, snap.uid);
                if (r == MF_AUTH_OK) {
                    authed = true;
                    used_name = names[ki];
                    used_b = (kb == 1);
                    no_rsp_streak = 0;
                } else if (r == MF_AUTH_NO_RSP) {
                    if (++no_rsp_streak >= 3) {
                        ESP_LOGW(TAG, "MF DUMP: card gone (no response x3), aborting");
                        card_gone = true;
                    }
                } else {
                    no_rsp_streak = 0;
                }
            }
        }
        if (card_gone) break;
        if (!authed) {
            ESP_LOGI(TAG, "MF SECT %02d LOCKED (no key worked)", sector);
            continue;
        }
        open_sectors++;
        ESP_LOGI(TAG, "MF SECT %02d OPEN with %s key %c", sector, used_name, used_b ? 'B' : 'A');
        for (int b = 0; b < 4; b++) {
            uint8_t blk = (uint8_t)(first_block + b);
            uint8_t data[16];
            if (!mf_read_block(blk, data)) {
                ESP_LOGW(TAG, "MF SECT %02d BLK %02d READ FAIL", sector, blk);
                continue;
            }
            char pfx[24];
            snprintf(pfx, sizeof(pfx), "MF S%02d B%02d", sector, blk);
            log_hex_buf(pfx, data, 16);
            int32_t val;
            uint8_t addr;
            if (mf_is_value_block(data, &val, &addr)) {
                ESP_LOGI(TAG, "MF S%02d B%02d *** VALUE BLOCK: %ld (addr %u) ***",
                         sector, blk, (long)val, (unsigned)addr);
            }
        }
    }

    ESP_LOGI(TAG, "MF DUMP done: %d/16 sectors open", open_sectors);
    char msg[64];
    snprintf(msg, sizeof(msg), "MF dump: %d/16 sectors open", open_sectors);
    nfc_set_msg(BSP_NFC_STATE_CARD_FOUND, msg);
    bsp_audio_play_chime_async(); /* done signal: card can be removed */
}

/* ==================== Card Emulation: T4T NDEF ===========================
 * The emulated card is a Type 4 Tag carrying one NDEF URI record.
 * Content is built at runtime so the URI length is never hand-counted:
 *   CC file (E103, 15 bytes):
 *     00 0F | 20 | 00 3B | 00 34 | 04 06 E1 04 01 00 00 00
 *   NDEF file (E104): 2-byte length + NDEF record
 *     D1 01 <plen> 55 <id> <URI>
 *     id 0x04 = "https://" prefix, 0x00 = full URI (custom scheme test)
 * A phone tapping the device reads the URL and shows the open-link
 * notification (iOS background tag reading, no app needed).
 * ------------------------------------------------------------------------- */

/* NFCID1 presented by the emulated card. First byte 0x08 marks a
 * dynamic/random UID per NFC Forum (this UID is fixed in code). */
static const uint8_t s_ce_nfcid1[4] = { 0x08, 0x11, 0x22, 0x33 };

/* CC file: CCLEN=0x000F, ver 0x20, MLe=0x003B, MLc=0x0034,
 * TLV: 04 06 E104, max NDEF 0x0100, read 0x00, write 0x00. */
static const uint8_t s_ce_cc_file[15] = {
    0x00, 0x0F, 0x20, 0x00, 0x3B, 0x00, 0x34,
    0x04, 0x06, 0xE1, 0x04, 0x01, 0x00, 0x00, 0x00
};

static uint8_t s_ce_ndef_file[64];
static uint16_t s_ce_ndef_file_len = 0;
static bool s_ce_ndef_ready = false;
/* File currently selected by the reader: 0xE103 (CC), 0xE104 (NDEF), 0 = none */
static uint16_t s_ce_selected_file = 0;

static void ce_build_ndef(void)
{
    if (s_ce_ndef_ready) return;
    /* TEST: profile/chat deep link with the user's WeChat ID.
     * dl/chat?ID is the best-documented format for addressing a specific
     * user, though reports say WeChat ignores the ID since 6.3.25. */
    static const char uri[] = "weixin://dl/chat?G3428219";
    size_t uri_len = sizeof(uri) - 1;
    if (7 + uri_len > sizeof(s_ce_ndef_file)) {
        uri_len = sizeof(s_ce_ndef_file) - 7;
    }
    uint8_t payload_len = (uint8_t)(1 + uri_len); /* 0x00 + URI */
    uint8_t rec_len = (uint8_t)(4 + payload_len); /* hdr+type+len+payload */
    s_ce_ndef_file[0] = 0x00;
    s_ce_ndef_file[1] = rec_len;
    s_ce_ndef_file[2] = 0xD1; /* MB=1 ME=1 SR=1 TNF=1 (well-known) */
    s_ce_ndef_file[3] = 0x01; /* Type length = 1 ('U') */
    s_ce_ndef_file[4] = payload_len;
    s_ce_ndef_file[5] = 0x55; /* Type 'U' (URI) */
    s_ce_ndef_file[6] = 0x00; /* URI identifier: none, full URI follows */
    memcpy(&s_ce_ndef_file[7], uri, uri_len);
    s_ce_ndef_file_len = (uint16_t)(2 + rec_len);
    s_ce_ndef_ready = true;
    ESP_LOGI(TAG, "NFC CE: NDEF ready (%u bytes) %s",
             (unsigned)s_ce_ndef_file_len, uri);
}

static void ce_send_rapdu(const uint8_t *data, size_t data_len, uint16_t sw)
{
    uint8_t frame[64];
    size_t total = data_len + 2;
    if (total > sizeof(frame) - 3) {
        ESP_LOGW(TAG, "NFC CE: R-APDU too long (%u)", (unsigned)total);
        return;
    }
    frame[0] = 0x00; /* NCI Data: MT=0, PBF=0, CID=0 */
    frame[1] = 0x00; /* RFU */
    frame[2] = (uint8_t)total;
    if (data_len > 0) memcpy(&frame[3], data, data_len);
    frame[3 + data_len] = (uint8_t)(sw >> 8);
    frame[4 + data_len] = (uint8_t)(sw & 0xFF);
    pn7160_nci_send(frame, 3 + total);
    log_hex_buf("NFC CE R-APDU", &frame[3], total);
}

/* Handle one C-APDU from the reader and send the R-APDU. */
static void ce_handle_apdu(const uint8_t *capdu, size_t capdu_len)
{
    log_hex_buf("NFC CE C-APDU", capdu, capdu_len);
    if (capdu_len < 4) { ce_send_rapdu(NULL, 0, 0x6700); return; }

    uint8_t cla = capdu[0];
    uint8_t ins = capdu[1];
    if (cla != 0x00) { ce_send_rapdu(NULL, 0, 0x6E00); return; }

    if (ins == 0xA4) { /* SELECT */
        if (capdu_len < 5) { ce_send_rapdu(NULL, 0, 0x6700); return; }
        uint8_t p1 = capdu[2];
        uint8_t lc = capdu[4];
        if (p1 == 0x04) { /* Select by AID */
            static const uint8_t ndef_aid[7] = { 0xD2, 0x76, 0x00, 0x00, 0x85, 0x01, 0x01 };
            if (lc == 7 && capdu_len >= (size_t)(5 + lc) &&
                memcmp(&capdu[5], ndef_aid, 7) == 0) {
                s_ce_selected_file = 0;
                ce_send_rapdu(NULL, 0, 0x9000);
            } else {
                ce_send_rapdu(NULL, 0, 0x6A82);
            }
        } else if (p1 == 0x00) { /* Select by File ID */
            if (lc == 2 && capdu_len >= 7) {
                uint16_t fid = (uint16_t)((capdu[5] << 8) | capdu[6]);
                if (fid == 0xE103 || fid == 0xE104) {
                    s_ce_selected_file = fid;
                    ce_send_rapdu(NULL, 0, 0x9000);
                } else {
                    ce_send_rapdu(NULL, 0, 0x6A82);
                }
            } else {
                ce_send_rapdu(NULL, 0, 0x6700);
            }
        } else {
            ce_send_rapdu(NULL, 0, 0x6A86);
        }
        return;
    }

    if (ins == 0xB0) { /* READ BINARY */
        if (capdu_len < 5) { ce_send_rapdu(NULL, 0, 0x6700); return; }
        uint16_t offset = (uint16_t)((capdu[2] << 8) | capdu[3]);
        uint16_t le = capdu[4] == 0 ? 256 : capdu[4];
        const uint8_t *file = NULL;
        uint16_t file_len = 0;
        if (s_ce_selected_file == 0xE103) {
            file = s_ce_cc_file;
            file_len = (uint16_t)sizeof(s_ce_cc_file);
        } else if (s_ce_selected_file == 0xE104) {
            file = s_ce_ndef_file;
            file_len = s_ce_ndef_file_len;
        } else {
            ce_send_rapdu(NULL, 0, 0x6986); /* no file selected */
            return;
        }
        if (offset >= file_len) { ce_send_rapdu(NULL, 0, 0x6B00); return; }
        uint16_t avail = (uint16_t)(file_len - offset);
        uint16_t n = le < avail ? le : avail;
        ce_send_rapdu(&file[offset], n, 0x9000);
        if (s_ce_selected_file == 0xE104) {
            bool first_read_this_tap = false;
            portENTER_CRITICAL(&s_nfc_lock);
            if (!s_st.ce_ndef_read) {
                s_st.ce_ndef_read = true;
                s_st.ce_read_count++;
                first_read_this_tap = true;
            }
            portEXIT_CRITICAL(&s_nfc_lock);
            nfc_set_msg(BSP_NFC_STATE_CARD_FOUND, "NDEF URL read by phone!");
            if (first_read_this_tap) {
                ESP_LOGI(TAG, "NFC CE: phone read NDEF (%u bytes @%u, reads=%lu)",
                         (unsigned)n, (unsigned)offset, (unsigned long)s_st.ce_read_count);
            }
        }
        return;
    }

    ce_send_rapdu(NULL, 0, 0x6D00); /* INS not supported */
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

/* ==================== Card Emulation: listen-mode setup =================
 * Same RF path as reader mode (SW1=1, VEN=1) but the PN7160 is configured
 * as a LISTENER: it waits for a phone's RF field, then the DH (ESP32)
 * answers the ISO-DEP APDUs in software (T4T NDEF, see above).
 * Steps: RESET -> INIT -> NXP ext -> DISCOVER_MAP -> SET_CONFIG
 * (LA_SEL_INFO + LA_NFCID1) -> SET_LISTEN_MODE_ROUTING (ISO-DEP + NFC-A
 * to DH) -> RF_DISCOVER (NFC-A Listen only).
 * ------------------------------------------------------------------------- */
static bool pn7160_start_ce(void)
{
    ce_build_ndef();

    i2c_master_bus_handle_t bus = bsp_i2c_get_bus();
    if (!bus) return false;

    /* 1. Route RF switch to PN7160 (SW1=1) and pulse VEN, same as reader */
    bsp_ioexp_set_mask((1U << IOEXP_PIN_RF_SW1) | (1U << IOEXP_PIN_RF_SW2) | (1U << IOEXP_PIN_NFC_VEN),
                       (1U << IOEXP_PIN_RF_SW1)); /* SW1=1 (ACTIVE RF), SW2=0, VEN=0 first */
    vTaskDelay(pdMS_TO_TICKS(15));
    bsp_ioexp_set_pin(IOEXP_PIN_NFC_VEN, true);
    vTaskDelay(pdMS_TO_TICKS(35));

    /* Verify live physical pin readback on PI4IOE5V6408 (bit0=SW1, bit2=VEN) */
    bsp_ioexp_status_t io_chk;
    if (bsp_ioexp_read_status(&io_chk) == ESP_OK) {
        ESP_LOGI(TAG, "IOExp pin readback in CE: OUT=0x%02X IN=0x%02X (SW1_actual=%d VEN_actual=%d)",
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
    s_st.ce_active = false;
    s_st.ce_ndef_read = false;
    s_ce_selected_file = 0;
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

    /* 6. RF_DISCOVER_MAP_CMD: map ISO-DEP -> ISO-DEP (same as reader) */
    const uint8_t cmd_map[] = {
        0x21, 0x00, 0x10, 0x05,
        0x01, 0x01, 0x01, /* T1T -> Frame */
        0x02, 0x01, 0x01, /* T2T -> Frame */
        0x03, 0x01, 0x01, /* T3T -> Frame */
        0x04, 0x01, 0x02, /* ISO-DEP -> ISO-DEP */
        0x80, 0x01, 0x80, /* MIFARE -> NXP MIFARE */
    };
    pn7160_transceive(cmd_map, sizeof(cmd_map), rsp, sizeof(rsp), &rlen, 0x41, 0x00);

    /* 7. CORE_SET_CONFIG_CMD: LA_SEL_INFO=0x20 (ISO-DEP), LA_NFCID1 */
    uint8_t cmd_cfg[] = { 0x20, 0x02, 0x0A, 0x02, 0x32, 0x01, 0x20, 0x33, 0x04, 0, 0, 0, 0 };
    memcpy(&cmd_cfg[9], s_ce_nfcid1, sizeof(s_ce_nfcid1));
    if (!pn7160_transceive(cmd_cfg, sizeof(cmd_cfg), rsp, sizeof(rsp), &rlen, 0x40, 0x02) ||
        (rlen >= 4 && rsp[3] != 0x00)) {
        ESP_LOGW(TAG, "PN7160 CORE_SET_CONFIG failed (status=0x%02X)", rlen >= 4 ? rsp[3] : 0xFF);
        nfc_set_msg(BSP_NFC_STATE_NCI_ERROR, "PN7160 CE SET_CONFIG fail");
        return false;
    }

    /* 8. RF_SET_LISTEN_MODE_ROUTING_CMD: route ISO-DEP + NFC-A to the DH.
     * NCI 2.0 payload = [More=0x00][num entries][Type][Len][Value]...
     * Entry value = [NFCEE=0x00 (DH)][Power=0x01][Protocol/Technology].
     * Exact bytes from NXP PN7160 card-mode reference (UM11495/AN13861
     * community example). The first attempt omitted the leading More
     * byte and used 2-byte values, which the chip rejected with
     * STATUS_FAILED 0x03. */
    const uint8_t cmd_route[] = {
        0x21, 0x01, 0x0C, 0x00, 0x02,
        0x01, 0x03, 0x00, 0x01, 0x04, /* Protocol ISO-DEP -> DH */
        0x00, 0x03, 0x00, 0x01, 0x00, /* Technology NFC-A -> DH */
    };
    if (!pn7160_transceive(cmd_route, sizeof(cmd_route), rsp, sizeof(rsp), &rlen, 0x41, 0x01) ||
        (rlen >= 4 && rsp[3] != 0x00)) {
        ESP_LOGW(TAG, "PN7160 RF_SET_LISTEN_MODE_ROUTING failed (status=0x%02X)", rlen >= 4 ? rsp[3] : 0xFF);
        nfc_set_msg(BSP_NFC_STATE_NCI_ERROR, "PN7160 listen routing fail");
        return false;
    }

    /* 9. RF_DISCOVER_CMD: NFC-A Listen only */
    const uint8_t cmd_disc[] = {
        0x21, 0x03, 0x03, 0x01,
        0x80, 0x01, /* NFC-A Listen */
    };
    if (!pn7160_transceive(cmd_disc, sizeof(cmd_disc), rsp, sizeof(rsp), &rlen, 0x41, 0x03) ||
        (rlen >= 4 && rsp[3] != 0x00)) {
        ESP_LOGW(TAG, "PN7160 CE RF_DISCOVER failed (status=0x%02X)", rlen >= 4 ? rsp[3] : 0xFF);
        nfc_set_msg(BSP_NFC_STATE_NCI_ERROR, "PN7160 CE RF_DISCOVER fail");
        return false;
    }

    nfc_set_msg(BSP_NFC_STATE_SCANNING, "PN7160 CE Listen (NDEF ready)");
    ESP_LOGI(TAG, "PN7160 CE listening: UID %02X:%02X:%02X:%02X, NDEF %u bytes",
             s_ce_nfcid1[0], s_ce_nfcid1[1], s_ce_nfcid1[2], s_ce_nfcid1[3],
             (unsigned)s_ce_ndef_file_len);
    return true;
}

static void restore_passive_rf_hw(bsp_nfc_mode_t passive_mode)
{
    bsp_ioexp_set_pin(IOEXP_PIN_NFC_VEN, false);
    vTaskDelay(pdMS_TO_TICKS(5));
    uint8_t val = (passive_mode == BSP_NFC_MODE_CARD2) ? (1U << IOEXP_PIN_RF_SW2) : 0x00;
    bsp_ioexp_set_mask((1U << IOEXP_PIN_RF_SW1) | (1U << IOEXP_PIN_RF_SW2), val);
}

static void apply_passive_mode(bsp_nfc_mode_t mode)
{
    /* Power down PN7160 FIRST before switching RF path! */
    esp_err_t e1 = bsp_ioexp_set_pin(IOEXP_PIN_NFC_VEN, false);
    vTaskDelay(pdMS_TO_TICKS(5));

    /* Standard PE42421 Table 4 polarity (both U11 & U10: CTRL=0 -> RF1, CTRL=1 -> RF2):
     *   CARD 1: SW1=0 (RF1=RF_SW_MID), SW2=0 (RF1=PAD_CUID1_A) -> OUT=0x00
     *   CARD 2: SW1=0 (RF1=RF_SW_MID), SW2=1 (RF2=PAD_CUID2_A) -> OUT=0x02 */
    uint8_t val = (mode == BSP_NFC_MODE_CARD2) ? (1U << IOEXP_PIN_RF_SW2) : 0x00;
    esp_err_t e2 = bsp_ioexp_set_mask((1U << IOEXP_PIN_RF_SW1) | (1U << IOEXP_PIN_RF_SW2), val);
    if (e1 != ESP_OK || e2 != ESP_OK) {
        ESP_LOGW(TAG, "Passive NFC switch I2C failed (e1=%s e2=%s)",
                 esp_err_to_name(e1), esp_err_to_name(e2));
        nfc_set_msg(BSP_NFC_STATE_NO_CHIP, "PI4IOE5V6408 I2C write failed");
        return;
    }

    portENTER_CRITICAL(&s_nfc_lock);
    s_st.mode = mode;
    s_st.last_passive_mode = mode;
    s_st.card_present = false;
    s_st.ce_active = false;
    s_st.ce_ndef_read = false;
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
    uint8_t ntf[260];
    bool discovery_running = false;
    bool ce_running = false;
    int64_t reactivate_at_us = 0;

    while (1) {
        if (s_mode_dirty) {
            bsp_nfc_mode_t m;
            uint32_t seq;
            bsp_nfc_mode_t fallback_passive;
            portENTER_CRITICAL(&s_nfc_lock);
            s_mode_dirty = false;
            m = s_req_mode;
            seq = s_st.req_seq;
            fallback_passive = s_st.last_passive_mode;
            portEXIT_CRITICAL(&s_nfc_lock);

            discovery_running = false;
            ce_running = false;
            reactivate_at_us = 0;

            if (!bsp_ioexp_is_ready()) {
                nfc_set_msg(BSP_NFC_STATE_NO_CHIP, "PI4IOE5V6408 (0x44) not found");
                portENTER_CRITICAL(&s_nfc_lock);
                s_st.done_seq = seq;
                portEXIT_CRITICAL(&s_nfc_lock);
                continue;
            }

            if (m == BSP_NFC_MODE_CARD1 || m == BSP_NFC_MODE_CARD2) {
                apply_passive_mode(m);
            } else if (m == BSP_NFC_MODE_CE) {
                portENTER_CRITICAL(&s_nfc_lock);
                s_st.card_present = false;
                s_st.ce_active = false;
                s_st.ce_ndef_read = false;
                portEXIT_CRITICAL(&s_nfc_lock);
                nfc_set_msg(BSP_NFC_STATE_STARTING, "Waking PN7160 for CE...");
                ce_running = pn7160_start_ce();
                if (ce_running) {
                    portENTER_CRITICAL(&s_nfc_lock);
                    s_st.mode = BSP_NFC_MODE_CE;
                    portEXIT_CRITICAL(&s_nfc_lock);
                } else {
                    /* Fail-safe: power down PN7160 and reconnect last passive CUID card,
                     * while keeping NO_CHIP / NCI_ERROR state visible to UI! */
                    restore_passive_rf_hw(fallback_passive);
                    portENTER_CRITICAL(&s_nfc_lock);
                    s_st.mode = fallback_passive;
                    portEXIT_CRITICAL(&s_nfc_lock);
                }
            } else {
                portENTER_CRITICAL(&s_nfc_lock);
                s_st.card_present = false;
                portEXIT_CRITICAL(&s_nfc_lock);
                nfc_set_msg(BSP_NFC_STATE_STARTING, "Waking PN7160 (SW1=1, VEN=1)...");
                discovery_running = pn7160_start_discovery();
                if (discovery_running) {
                    portENTER_CRITICAL(&s_nfc_lock);
                    s_st.mode = BSP_NFC_MODE_ACTIVE;
                    portEXIT_CRITICAL(&s_nfc_lock);
                } else {
                    restore_passive_rf_hw(fallback_passive);
                    portENTER_CRITICAL(&s_nfc_lock);
                    s_st.mode = fallback_passive;
                    portEXIT_CRITICAL(&s_nfc_lock);
                }
            }

            portENTER_CRITICAL(&s_nfc_lock);
            s_st.done_seq = seq;
            portEXIT_CRITICAL(&s_nfc_lock);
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
                    /* MIFARE Classic on the NXP MIFARE interface: dump sectors */
                    bsp_nfc_status_t snap2;
                    bsp_nfc_get_status(&snap2);
                    if (s_last_rf_intf == 0x80 &&
                        (snap2.sak == 0x08 || snap2.sak == 0x18)) {
                        mf_dump_card();
                    }
                    reactivate_at_us = esp_timer_get_time() + 1400000LL; /* re-arm in 1.4s */
                } else {
                    log_hex_buf("NCI ASYNC NTF", ntf, n);
                    portENTER_CRITICAL(&s_nfc_lock);
                    for (size_t i = 0; i < 4 && i < n; i++) s_st.last_err_ntf[i] = ntf[i];
                    portEXIT_CRITICAL(&s_nfc_lock);
                }
            }
        }

        if (ce_running) {
            size_t n = 0;
            if (pn7160_nci_recv(ntf, sizeof(ntf), &n, 60)) {
                if (n >= 3 && ntf[0] == 0x61 && ntf[1] == 0x05) {
                    /* RF_INTF_ACTIVATED_NTF: a phone is reading the emulated card */
                    portENTER_CRITICAL(&s_nfc_lock);
                    s_st.ce_active = true;
                    s_st.ce_ndef_read = false;
                    s_st.ce_tap_count++;
                    uint32_t taps = s_st.ce_tap_count;
                    portEXIT_CRITICAL(&s_nfc_lock);
                    char msg[48];
                    snprintf(msg, sizeof(msg), "Phone tapped! (#%lu)", (unsigned long)taps);
                    nfc_set_msg(BSP_NFC_STATE_CARD_FOUND, msg);
                    ESP_LOGI(TAG, "NFC CE: phone tapped (#%lu)", (unsigned long)taps);
                    /* Subtle alignment tick only; completion chime+HAP_SUCCESS fires once NDEF is read */
                    bsp_haptic_play_async(BSP_HAPTIC_TICK);
                } else if (n >= 3 && ntf[0] == 0x61 && ntf[1] == 0x06) {
                    /* RF_DEACTIVATED_NTF: phone left, back to listening */
                    portENTER_CRITICAL(&s_nfc_lock);
                    s_st.ce_active = false;
                    s_st.ce_ndef_read = false;
                    portEXIT_CRITICAL(&s_nfc_lock);
                    nfc_set_msg(BSP_NFC_STATE_SCANNING, "PN7160 CE Listen (NDEF ready)");
                    ESP_LOGI(TAG, "NFC CE: phone left, listening again");
                } else if (n >= 3 && (ntf[0] & 0xE0) == 0x00) {
                    /* NCI Data packet: C-APDU from the reader */
                    ce_handle_apdu(&ntf[3], n - 3);
                } else {
                    log_hex_buf("NFC CE ASYNC", ntf, n);
                }
            }
        }

        if (!discovery_running && !ce_running) {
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
    portENTER_CRITICAL(&s_nfc_lock);
    s_req_mode = BSP_NFC_MODE_CARD1;
    s_st.req_seq = 1;
    s_st.done_seq = 0;
    s_mode_dirty = true;
    portEXIT_CRITICAL(&s_nfc_lock);

    /* Permanent non-NVS worker: place 4KB stack in PSRAM (TCB stays in internal RAM) */
    BaseType_t ok = xTaskCreatePinnedToCoreWithCaps(nfc_worker_task, "nfc_task",
                                                    4096, NULL, 4, NULL, 0,
                                                    MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    ESP_RETURN_ON_FALSE(ok == pdPASS, ESP_ERR_NO_MEM, TAG, "Create nfc_task failed");

    s_inited = true;
    return ESP_OK;
}

esp_err_t bsp_nfc_set_mode(bsp_nfc_mode_t mode)
{
    if (!s_inited) return ESP_ERR_INVALID_STATE;
    portENTER_CRITICAL(&s_nfc_lock);
    s_req_mode = mode;
    s_st.req_seq++;
    s_mode_dirty = true;
    portEXIT_CRITICAL(&s_nfc_lock);
    return ESP_OK;
}

bsp_nfc_mode_t bsp_nfc_get_last_passive_mode(void)
{
    portENTER_CRITICAL(&s_nfc_lock);
    bsp_nfc_mode_t m = s_st.last_passive_mode;
    portEXIT_CRITICAL(&s_nfc_lock);
    return m;
}

void bsp_nfc_get_status(bsp_nfc_status_t *out)
{
    if (!out) return;
    portENTER_CRITICAL(&s_nfc_lock);
    *out = s_st;
    portEXIT_CRITICAL(&s_nfc_lock);
}

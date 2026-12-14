#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    BSP_NFC_MODE_CARD1 = 0,     /* Passive CUID Card 1 (SW1=0, SW2=0, PN7160 OFF) */
    BSP_NFC_MODE_CARD2 = 1,     /* Passive CUID Card 2 (SW1=0, SW2=1, PN7160 OFF) */
    BSP_NFC_MODE_ACTIVE = 2,    /* Active PN7160 NCI 2.0 Reader (SW1=1, VEN=1) */
    BSP_NFC_MODE_CE = 3,        /* PN7160 NCI 2.0 Card Emulation, T4T NDEF (SW1=1, VEN=1) */
} bsp_nfc_mode_t;

typedef enum {
    BSP_NFC_STATE_PASSIVE = 0,
    BSP_NFC_STATE_STARTING,
    BSP_NFC_STATE_SCANNING,
    BSP_NFC_STATE_CARD_FOUND,
    BSP_NFC_STATE_NO_CHIP,
    BSP_NFC_STATE_NCI_ERROR,
} bsp_nfc_state_t;

typedef struct {
    bsp_nfc_mode_t mode;
    bsp_nfc_state_t state;
    bool pn7160_ack;
    bool irq_pin_seen_high;
    uint8_t nci_ver;
    uint8_t fw_ver[3];
    char status_msg[64];

    /* PN7160 Hardware Self-Test (TEST_ANTENNA 0x2F 0x3D) */
    bool self_test_done;
    uint8_t txldo_status;
    uint16_t txldo_val;
    uint8_t agc_status;
    uint16_t agc_val;
    uint8_t last_err_ntf[4];

    /* Last detected card in ACTIVE mode */
    bool card_present;
    uint32_t detect_count;
    uint8_t uid[10];
    uint8_t uid_len;
    uint8_t atqa[2];
    uint8_t sak;
    char tech_name[24];
    char card_type[28];

    /* PN7160 Card Emulation (CE mode): phone tapped the device */
    bool ce_active;
    uint32_t ce_tap_count;
    bool ce_ndef_read;
    uint32_t ce_read_count;

    /* Monotonic request/completion counters for race-free UI & BOOT confirmation */
    uint32_t req_seq;
    uint32_t done_seq;
    bsp_nfc_mode_t last_passive_mode;
} bsp_nfc_status_t;

esp_err_t bsp_nfc_init(void);
esp_err_t bsp_nfc_set_mode(bsp_nfc_mode_t mode);
bsp_nfc_mode_t bsp_nfc_get_last_passive_mode(void);
void bsp_nfc_get_status(bsp_nfc_status_t *out);

#ifdef __cplusplus
}
#endif

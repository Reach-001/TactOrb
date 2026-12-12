#pragma once

#include "bsp_i2c.h"

#ifdef __cplusplus
extern "C" {
#endif

void hw_diag_ui_create(const bsp_i2c_scan_result_t *initial_i2c);
void hw_diag_ui_destroy(void);
void hw_diag_ui_goto_page(int page);
int hw_diag_ui_get_page(void);

#ifdef __cplusplus
}
#endif

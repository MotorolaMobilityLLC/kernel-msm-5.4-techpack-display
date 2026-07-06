/*
 * Copyright (c) 2026 Motorola Mobility LLC. All rights reserved.
 */

#ifndef _DSI_DISPLAY_TEMP_COMP_H_
#define _DSI_DISPLAY_TEMP_COMP_H_

#include "dsi_display.h"

void dsi_display_temp_comp_init(struct dsi_display *display);
void dsi_display_temp_comp_deinit(struct dsi_display *display);
void dsi_display_temp_comp_update(struct dsi_display *display);
void dsi_display_temp_comp_update_locked(struct dsi_display *display);
void dsi_display_temp_comp_active_update(struct dsi_display *display);
void dsi_display_temp_comp_active_update_locked(struct dsi_display *display);
void dsi_display_temp_comp_start_polling(struct dsi_display *display);
void dsi_display_temp_comp_stop_polling(struct dsi_display *display);

#endif /* _DSI_DISPLAY_TEMP_COMP_H_ */

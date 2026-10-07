/*
 * Copyright (c) 2026 Motorola Mobility LLC. All rights reserved.
 */

#define pr_fmt(fmt)	"msm-dsi-temp-comp:[%s] " fmt, __func__

#include <linux/thermal.h>
#include <linux/slab.h>
#include <linux/string.h>
#include "dsi_hfi.h"
#include "sde_connector.h"
#include "dsi_display_temp_comp.h"

#define DSI_TEMP_COMP_DEFAULT_BIN_25C 4

static int dsi_display_temp_comp_send_cmds(struct dsi_display *display, int bin)
{
	int rc = 0;
	struct dsi_panel *panel;
	u8 *cmds;
	u32 len, offset = 0;

	if (!display || !display->panel || !display->panel->cur_mode)
		return -EINVAL;

	panel = display->panel;

	if (!panel->panel_initialized) {
		DSI_INFO("MOT_TEMP_COMP: [%s] panel not initialized, skip\n", display->name);
		return 0;
	}

	if (!display->temp_comp_enabled || !display->temp_comp_command ||
	    !display->temp_comp_cmds)
		return 0;

	if (display->last_sent_temp_bin == bin) {
		return 0;
	}

	DSI_INFO("MOT_TEMP_COMP: [%s] bin=%d, val=0x%02x\n",
			display->name, bin, display->temp_comp_cmds[bin]);

	if (bin < 0 || bin >= (int)display->temp_bins_count) {
		DSI_ERR("MOT_TEMP_COMP: [%s] invalid bin index %d\n", display->name, bin);
		return -EINVAL;
	}

	/* Clone the DTSI template to a temporary buffer */
	len = display->temp_comp_command_len;
	cmds = kmemdup(display->temp_comp_command, len, GFP_KERNEL);
	if (!cmds)
		return -ENOMEM;

	/* Iterate through commands in the buffer and dynamically update 0x86 */
	while (offset + 7 <= len) {
		u8 payload_len = cmds[offset + 6];
		u8 *payload = &cmds[offset + 7];

		if (offset + 7 + payload_len > len)
			break;

		/* Replace Temperature Parameters (Reg 0x86) */
		if (payload[0] == 0x86 && payload_len >= 2) {
			payload[1] = display->temp_comp_cmds[bin];
			DSI_INFO("MOT_TEMP_COMP: [%s] update 0x86: 0x%02x\n",
					display->name, payload[1]);
		}

		/* Encapsulate into dsi_cmd_desc and send */
		if (panel->panel_initialized) {
			struct dsi_cmd_desc desc;
			memset(&desc, 0, sizeof(desc));
			desc.msg.type = cmds[offset];
			desc.msg.tx_len = payload_len;
			desc.msg.tx_buf = payload;
			desc.msg.flags = MIPI_DSI_MSG_USE_LPM;

			if (panel->disp_op == MSM_DISP_OP_HFI)
				rc = dsi_hfi_host_transfer_sub(panel->host, &desc);
			else
				rc = (int)dsi_host_transfer_sub(panel->host, &desc, false);

			if (rc < 0) {
				DSI_ERR("failed to send cmd at offset %d, rc=%d\n", offset, rc);
				break;
			}
		}
		offset += 7 + payload_len;
	}

	if (rc >= 0) {
		display->last_sent_temp_bin = bin;
	}

	kfree(cmds);
	return rc;
}

static int dsi_display_temp_comp_cmds_wrapper(struct dsi_display *display, int bin)
{
	int rc;

	if (!display || !display->panel)
		return -EINVAL;

	mutex_lock(&display->panel->panel_lock);
	rc = dsi_display_temp_comp_send_cmds(display, bin);
	mutex_unlock(&display->panel->panel_lock);

	return rc;
}

static struct thermal_zone_device *dsi_display_temp_comp_get_tz(struct dsi_display *display)
{
	if (!display->tz_dev) {
		display->tz_dev = thermal_zone_get_zone_by_name(display->temp_comp_tz_name);
		if (IS_ERR_OR_NULL(display->tz_dev)) {
			display->tz_dev = NULL;
		} else {
			DSI_INFO("MOT_TEMP_COMP: [%s] bound to thermal zone: %s\n",
					display->name, display->temp_comp_tz_name);
		}
	}
	return display->tz_dev;
}

static int dsi_display_get_temp_bin(struct dsi_display *display, int temp_millicelsius)
{
	int i;
	int temp_c = temp_millicelsius / 1000;

	if (!display->temp_bins || display->temp_bins_count == 0)
		return DSI_TEMP_COMP_DEFAULT_BIN_25C;

	for (i = 0; i < display->temp_bins_count; i++) {
		if (temp_c >= display->temp_bins[i]) {
			DSI_DEBUG("MOT_TEMP_COMP: temp=%dC, matched bin=%d (threshold=%d)\n",
					temp_c, i, display->temp_bins[i]);
			return i;
		}
	}
	DSI_DEBUG("MOT_TEMP_COMP: temp=%dC, matched lowest bin=%d\n",
			temp_c, display->temp_bins_count - 1);
	return display->temp_bins_count - 1; /* Lowest bin */
}

static void dsi_display_temp_comp_active_fetch(struct dsi_display *display)
{
	int temp = 0;
	int rc;

	if (!dsi_display_temp_comp_get_tz(display))
		return;

	rc = thermal_zone_get_temp(display->tz_dev, &temp);
	DSI_DEBUG("MOT_TEMP_COMP: [%s] active_fetch: tz=%s, raw_temp=%d, rc=%d\n",
			display->name, display->temp_comp_tz_name, temp, rc);
	if (!rc) {
		int bin = dsi_display_get_temp_bin(display, temp);
		mutex_lock(&display->temp_comp_lock);
		display->cur_temp_bin = bin;
		mutex_unlock(&display->temp_comp_lock);
	} else {
		DSI_ERR("MOT_TEMP_COMP: [%s] failed to get temp, rc=%d\n", display->name, rc);
	}
}

static void dsi_display_temp_comp_worker(struct work_struct *work)
{
	struct dsi_display *display = container_of(work, struct dsi_display,
						temp_comp_work.work);
	int temp = 0;
	int rc;

	if (!display || !display->temp_comp_enabled || !display->temp_comp_work_running)
		return;

	if (display->drm_conn) {
		struct sde_connector *sde_conn = to_sde_connector(display->drm_conn);
		if (sde_conn && sde_conn->lp_mode != SDE_MODE_DPMS_ON)
			goto schedule;
	}

	if (!dsi_display_temp_comp_get_tz(display))
		goto schedule;

	rc = thermal_zone_get_temp(display->tz_dev, &temp);
	DSI_DEBUG("MOT_TEMP_COMP: [%s] polling: tz=%s, raw_temp=%d, rc=%d\n",
			display->name, display->temp_comp_tz_name, temp, rc);
	if (!rc) {
		int bin = dsi_display_get_temp_bin(display, temp);
		bool changed = false;

		mutex_lock(&display->temp_comp_lock);
		if (display->cur_temp_bin != bin) {
			DSI_INFO("MOT_TEMP_COMP: [%s] bin change detected: %d -> %d\n",
					display->name, display->cur_temp_bin, bin);
			display->cur_temp_bin = bin;
			changed = true;
		}
		mutex_unlock(&display->temp_comp_lock);

		if (changed) {
			rc = dsi_display_temp_comp_cmds_wrapper(display, bin);
			if (rc < 0) {
				mutex_lock(&display->temp_comp_lock);
				display->cur_temp_bin = -1;
				mutex_unlock(&display->temp_comp_lock);
			}
		}
	}

schedule:
	if (display->temp_comp_work_running)
		schedule_delayed_work(&display->temp_comp_work, msecs_to_jiffies(5000));
}

void dsi_display_temp_comp_start_polling(struct dsi_display *display)
{
	if (!display || !display->temp_comp_enabled)
		return;

	mutex_lock(&display->temp_comp_lock);
	DSI_DEBUG("MOT_TEMP_COMP: [%s] start_polling called, currently running=%d\n",
			display->name, display->temp_comp_work_running);
	if (!display->temp_comp_work_running) {
		display->temp_comp_work_running = true;
		schedule_delayed_work(&display->temp_comp_work, 0);
		DSI_DEBUG("MOT_TEMP_COMP: [%s] polling task scheduled\n", display->name);
	}
	mutex_unlock(&display->temp_comp_lock);
}

void dsi_display_temp_comp_stop_polling(struct dsi_display *display)
{
	if (!display || !display->temp_comp_enabled)
		return;

	mutex_lock(&display->temp_comp_lock);
	DSI_DEBUG("MOT_TEMP_COMP: [%s] stop_polling called, currently running=%d\n",
			display->name, display->temp_comp_work_running);
	display->temp_comp_work_running = false;
	display->last_sent_temp_bin = -1;
	mutex_unlock(&display->temp_comp_lock);

	cancel_delayed_work_sync(&display->temp_comp_work);
	DSI_DEBUG("MOT_TEMP_COMP: [%s] polling task cancelled\n", display->name);
}

void dsi_display_temp_comp_update(struct dsi_display *display)
{
	int bin = -1;

	if (!display || !display->temp_comp_enabled)
		return;

	/* Fetch latest temperature before update to ensure current bin is accurate */
	dsi_display_temp_comp_active_fetch(display);

	mutex_lock(&display->temp_comp_lock);
	if (display->cur_temp_bin >= 0) {
		bin = display->cur_temp_bin;
	}
	mutex_unlock(&display->temp_comp_lock);

	if (bin >= 0) {
		int rc = dsi_display_temp_comp_cmds_wrapper(display, bin);
		if (rc < 0) {
			mutex_lock(&display->temp_comp_lock);
			display->cur_temp_bin = -1;
			mutex_unlock(&display->temp_comp_lock);
		}
	}
}

void dsi_display_temp_comp_update_locked(struct dsi_display *display)
{
	if (!display || !display->temp_comp_enabled)
		return;

	mutex_lock(&display->temp_comp_lock);
	if (display->cur_temp_bin >= 0) {
		/* Called from dsi_display_set_backlight which already holds panel_lock */
		int rc = dsi_display_temp_comp_send_cmds(display, display->cur_temp_bin);
		if (rc < 0) {
			display->cur_temp_bin = -1;
		}
	}
	mutex_unlock(&display->temp_comp_lock);
}

void dsi_display_temp_comp_active_update(struct dsi_display *display)
{
	if (!display || !display->temp_comp_enabled)
		return;

	dsi_display_temp_comp_active_fetch(display);
	dsi_display_temp_comp_update(display);
}

void dsi_display_temp_comp_active_update_locked(struct dsi_display *display)
{
	if (!display || !display->temp_comp_enabled)
		return;

	dsi_display_temp_comp_active_fetch(display);
	dsi_display_temp_comp_update_locked(display);
}

static int dsi_display_temp_comp_parse_dt(struct dsi_display *display)
{
	int rc = 0, i;
	struct device_node *of_node = display->panel_node;
	u32 count = 0;
	const char *tz_name;

	if (!of_node) {
		DSI_INFO("MOT_TEMP_COMP: panel node not found\n");
		return 0;
	}

	display->temp_comp_enabled = of_property_read_bool(of_node,
					"qcom,mdss-dsi-temp-comp-enabled");
	if (!display->temp_comp_enabled) {
		DSI_INFO("MOT_TEMP_COMP: temp comp not enabled in DT\n");
		return 0;
	}

	/* 0. Thermal Zone Name */
	rc = of_property_read_string(of_node, "qcom,mdss-dsi-temp-comp-tz-name", &tz_name);
	if (!rc) {
		strscpy(display->temp_comp_tz_name, tz_name, sizeof(display->temp_comp_tz_name));
	} else {
		strscpy(display->temp_comp_tz_name, "lcd-therm", sizeof(display->temp_comp_tz_name));
	}
	DSI_INFO("MOT_TEMP_COMP: using tz name: %s\n", display->temp_comp_tz_name);

	/* 1. Temp Bins */
	if (!of_find_property(of_node, "qcom,mdss-dsi-temp-bins", &count)) {
		DSI_ERR("MOT_TEMP_COMP: failed to find qcom,mdss-dsi-temp-bins\n");
		rc = -EINVAL; goto error;
	}
	display->temp_bins_count = count / sizeof(u32);
	display->temp_bins = devm_kcalloc(&display->pdev->dev,
					display->temp_bins_count, sizeof(int), GFP_KERNEL);
	if (!display->temp_bins) { rc = -ENOMEM; goto error; }
	of_property_read_u32_array(of_node, "qcom,mdss-dsi-temp-bins",
					(u32 *)display->temp_bins, display->temp_bins_count);

	/* Motorola negative temperature correction:
	 * Since the binning logic requires bins to be in descending order, we can
	 * automatically convert positive values to negative if they would break
	 * the descending order.
	 */
	for (i = 1; i < (int)display->temp_bins_count; i++) {
		if (display->temp_bins[i] > 0 &&
		    display->temp_bins[i] > display->temp_bins[i - 1]) {
			display->temp_bins[i] = -display->temp_bins[i];
		}
	}
	for (i = 0; i < (int)display->temp_bins_count; i++)
		DSI_INFO("MOT_TEMP_COMP: bin[%d] = %d\n", i, display->temp_bins[i]);

	/* 2. Temperature mapping table */
	if (!of_find_property(of_node, "qcom,mdss-dsi-temp-comp-cmds", &count)) {
		DSI_ERR("MOT_TEMP_COMP: failed to find qcom,mdss-dsi-temp-comp-cmds\n");
		rc = -EINVAL; goto error;
	}
	if (count < display->temp_bins_count) {
		DSI_ERR("temp-comp-cmds count %d too small for %d bins\n",
			count, display->temp_bins_count);
		rc = -EINVAL; goto error;
	}
	display->temp_comp_cmds = devm_kzalloc(&display->pdev->dev, count, GFP_KERNEL);
	if (!display->temp_comp_cmds) { rc = -ENOMEM; goto error; }
	of_property_read_u8_array(of_node, "qcom,mdss-dsi-temp-comp-cmds",
					display->temp_comp_cmds, count);
	for (i = 0; i < (int)count; i++)
		DSI_INFO("MOT_TEMP_COMP: temp_comp_cmd[%d] = 0x%02x\n", i, display->temp_comp_cmds[i]);

	/* 3. Command Template */
	display->temp_comp_command = (u8 *)of_get_property(of_node,
					"qcom,mdss-dsi-temp-comp-command", &count);
	display->temp_comp_command_len = count;
	DSI_INFO("MOT_TEMP_COMP: command template len = %d\n", count);

	return 0;
error:
	display->temp_comp_enabled = false;
	return rc;
}

void dsi_display_temp_comp_init(struct dsi_display *display)
{
	if (!display || !display->panel)
		return;

	dsi_display_temp_comp_parse_dt(display);

	if (!display->temp_comp_enabled)
		return;

	display->cur_temp_bin = DSI_TEMP_COMP_DEFAULT_BIN_25C; // Default to +25C
	display->last_sent_temp_bin = -1;
	mutex_init(&display->temp_comp_lock);
	INIT_DELAYED_WORK(&display->temp_comp_work, dsi_display_temp_comp_worker);

	DSI_INFO("dsi-temp-comp initialized successfully\n");
}

void dsi_display_temp_comp_deinit(struct dsi_display *display)
{
	if (!display || !display->temp_comp_enabled)
		return;

	dsi_display_temp_comp_stop_polling(display);
	mutex_destroy(&display->temp_comp_lock);
}

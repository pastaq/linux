// SPDX-License-Identifier: GPL-2.0-or-later
/*
 *  HID driver for Lenovo Legion Go series gamepads.
 *
 *  Copyright (c) 2026 Derek J. Clark <derekjohn.clark@gmail.com>
 *  Copyright (c) 2026 Valve Corporation
 */

#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/array_size.h>
#include <linux/cleanup.h>
#include <linux/completion.h>
#include <linux/container_of.h>
#include <linux/delay.h>
#include <linux/dev_printk.h>
#include <linux/device.h>
#include <linux/device/devres.h>
#include <linux/hid.h>
#include <linux/jiffies.h>
#include <linux/kstrtox.h>
#include <linux/led-class-multicolor.h>
#include <linux/mutex.h>
#include <linux/printk.h>
#include <linux/spinlock.h>
#include <linux/sysfs.h>
#include <linux/types.h>
#include <linux/unaligned.h>
#include <linux/usb.h>
#include <linux/workqueue.h>
#include <linux/workqueue_types.h>

#include "hid-ids.h"

#define GO_GP_INTF_IN		0x83
#define GO_INPUT_REPORT_ID	0x04
#define GO_OUTPUT_REPORT_ID	0x05
#define GO_GP_RESET_SUCCESS	0x01
#define GO_PACKET_SIZE		64
#define GO_COMMAND_TIMEOUT_MS	50
#define GO_VENDOR_USAGE_PAGE	0xFFA0

enum go_hw_gen {
	GO_GEN_2,
	GO_GEN_LEGACY,
};

enum dev_type {
	UNSPECIFIED,
	USB_MCU,
	TX_DONGLE,
	LEFT_CONTROLLER,
	RIGHT_CONTROLLER,
};

/*
 * Fields of an armed command a reply must agree with. The legacy protocol
 * identifies replies with a length byte instead of a request id, and some
 * commands echo a pad device rather than the requested one, so the
 * comparisons are opt-in per call.
 */
enum cmd_match {
	CMD_MATCH_ID	= BIT(0),
	CMD_MATCH_CMD	= BIT(1),
	CMD_MATCH_SUB	= BIT(2),
	CMD_MATCH_DEV	= BIT(3),
};

/* Lenovo replies identify a command and a sub-command, but have no sequence. */
struct hid_go_cmd {
	struct completion done;
	spinlock_t lock; /* protects fields below */
	bool pending;
	unsigned int match;
	u8 id;
	u8 command;
	u8 sub_command;
	u8 device;
	int result;
};

struct go_cfg_drvdata {
	/* Command State */
	struct delayed_work go_cfg_setup;
	struct hid_go_cmd cmd;
	struct hid_device *hdev;
	struct mutex cfg_mutex; /*ensure single synchronous output report*/
	bool legacy;
	unsigned long legacy_features;

	/* Gamepad Variables */
	u8 fps_mode;
	u8 gp_mode;
	u8 legacy_fps_switch;
	u8 legacy_fps_mode;
	u32 legacy_dpi_current;
	u32 legacy_dpi_values[4];
	u8 legacy_abxy_mode;
	u8 legacy_rgb_en;
	u8 legacy_rgb_quick_en;
	u8 legacy_rgb_quick_id;
	u8 legacy_gyro_status[RIGHT_CONTROLLER + 1];
	u8 legacy_legion_mode;
	u8 legacy_sensor_data[RIGHT_CONTROLLER + 1];
	u8 legacy_touchpad;
	u8 legacy_trigg_dz[RIGHT_CONTROLLER + 1];
	u8 legacy_trigg_margin[RIGHT_CONTROLLER + 1];
	u8 legacy_cal_mode;
	u8 legacy_battery[RIGHT_CONTROLLER + 1];
	u8 legacy_battery_state[RIGHT_CONTROLLER + 1];
	u8 legacy_cal_state[RIGHT_CONTROLLER + 1];
	u8 legacy_gyro_cal_state[RIGHT_CONTROLLER + 1];
	u8 legacy_link[RIGHT_CONTROLLER + 1];
	u8 gp_left_auto_sleep_time;
	u8 gp_left_gyro_cal_status;
	u8 gp_left_joy_cal_status;
	u8 gp_left_notify_en;
	u8 gp_left_rumble_mode;
	u8 gp_left_trigg_cal_status;
	u8 gp_right_auto_sleep_time;
	u8 gp_right_gyro_cal_status;
	u8 gp_right_joy_cal_status;
	u8 gp_right_notify_en;
	u8 gp_right_rumble_mode;
	u8 gp_right_trigg_cal_status;
	u8 gp_rumble_intensity;
	u8 imu_left_bypass_en;
	u8 imu_left_sensor_en;
	u8 imu_right_bypass_en;
	u8 imu_right_sensor_en;
	u32 mouse_dpi;
	u8 os_mode;
	u8 tp_en;
	u8 tp_vibration_en;
	u8 tp_vibration_intensity;

	/* RGB Variables */
	struct led_classdev_mc led_mc;
	u8 rgb_effect;
	u8 rgb_en;
	u8 rgb_mode;
	u8 rgb_profile;
	u8 rgb_speed;

	/* Version Data */
	bool legacy_version_ready[RIGHT_CONTROLLER + 1];
	u32 legacy_version[RIGHT_CONTROLLER + 1][3];
	u32 gp_left_version_firmware;
	u8 gp_left_version_gen;
	u32 gp_left_version_hardware;
	u32 gp_left_version_product;
	u32 gp_left_version_protocol;
	u32 gp_right_version_firmware;
	u8 gp_right_version_gen;
	u32 gp_right_version_hardware;
	u32 gp_right_version_product;
	u32 gp_right_version_protocol;
	u32 mcu_version_firmware;
	u8 mcu_version_gen;
	u32 mcu_version_hardware;
	u32 mcu_version_product;
	u32 mcu_version_protocol;
	u32 tx_dongle_version_firmware;
	u8 tx_dongle_version_gen;
	u32 tx_dongle_version_hardware;
	u32 tx_dongle_version_product;
	u32 tx_dongle_version_protocol;
};

struct go_cfg_attr {
	u8 index;
};

struct go_cal_cfg_attr {
	u8 index;
	u8 cal_type;
};

struct command_report {
	u8 report_id;
	u8 id;
	u8 cmd;
	u8 sub_cmd;
	u8 device_type;
	u8 data[59];
} __packed;

enum command_id {
	MCU_CONFIG_DATA = 0x00,
	OS_MODE_DATA = 0x06,
	GAMEPAD_DATA = 0x3c,
};

enum mcu_command_index {
	GET_VERSION_DATA = 0x02,
	GET_FEATURE_STATUS,
	SET_FEATURE_STATUS,
	GET_MOTOR_CFG,
	SET_MOTOR_CFG,
	GET_DPI_CFG,
	SET_DPI_CFG,
	SET_TRIGGER_CFG = 0x0a,
	SET_JOYSTICK_CFG = 0x0c,
	SET_GYRO_CFG = 0x0e,
	GET_RGB_CFG,
	SET_RGB_CFG,
	GET_DEVICE_STATUS = 0xa0,

};

enum enabled_status_index {
	FEATURE_UNKNOWN,
	FEATURE_ENABLED,
	FEATURE_DISABLED,
};

static const char *const enabled_status_text[] = {
	[FEATURE_UNKNOWN] = "unknown",
	[FEATURE_ENABLED] = "true",
	[FEATURE_DISABLED] = "false",
};

enum version_data_index {
	PRODUCT_VERSION = 0x02,
	PROTOCOL_VERSION,
	FIRMWARE_VERSION,
	HARDWARE_VERSION,
	HARDWARE_GENERATION,
};

enum feature_status_index {
	FEATURE_RESET_GAMEPAD = 0x02,
	FEATURE_IMU_BYPASS,
	FEATURE_IMU_ENABLE = 0x05,
	FEATURE_TOUCHPAD_ENABLE = 0x07,
	FEATURE_LIGHT_ENABLE,
	FEATURE_AUTO_SLEEP_TIME,
	FEATURE_FPS_SWITCH_STATUS = 0x0b,
	FEATURE_GAMEPAD_MODE = 0x0e,
};

#define FEATURE_OS_MODE 0x69

enum fps_switch_status_index {
	FPS_STATUS_UNKNOWN,
	GAMEPAD,
	FPS,
};

static const char *const fps_switch_text[] = {
	[FPS_STATUS_UNKNOWN] = "unknown",
	[GAMEPAD] = "gamepad",
	[FPS] = "fps",
};

enum gamepad_mode_index {
	GAMEPAD_MODE_UNKNOWN,
	XINPUT,
	DINPUT,
};

static const char *const gamepad_mode_text[] = {
	[GAMEPAD_MODE_UNKNOWN] = "unknown",
	[XINPUT] = "xinput",
	[DINPUT] = "dinput",
};

enum motor_cfg_index {
	MOTOR_CFG_ALL = 0x01,
	MOTOR_INTENSITY,
	VIBRATION_NOTIFY_ENABLE,
	RUMBLE_MODE,
	TP_VIBRATION_ENABLE,
	TP_VIBRATION_INTENSITY,
};

enum intensity_index {
	INTENSITY_UNKNOWN,
	INTENSITY_OFF,
	INTENSITY_LOW,
	INTENSITY_MEDIUM,
	INTENSITY_HIGH,
};

static const char *const intensity_text[] = {
	[INTENSITY_UNKNOWN] = "unknown",
	[INTENSITY_OFF] = "off",
	[INTENSITY_LOW] = "low",
	[INTENSITY_MEDIUM] = "medium",
	[INTENSITY_HIGH] = "high",
};

enum rumble_mode_index {
	RUMBLE_MODE_UNKNOWN,
	RUMBLE_MODE_FPS,
	RUMBLE_MODE_RACE,
	RUMBLE_MODE_AVERAGE,
	RUMBLE_MODE_SPG,
	RUMBLE_MODE_RPG,
};

static const char *const rumble_mode_text[] = {
	[RUMBLE_MODE_UNKNOWN] = "unknown",
	[RUMBLE_MODE_FPS] = "fps",
	[RUMBLE_MODE_RACE] = "racing",
	[RUMBLE_MODE_AVERAGE] = "standard",
	[RUMBLE_MODE_SPG] = "spg",
	[RUMBLE_MODE_RPG] = "rpg",
};

#define FPS_MODE_DPI		0x02
#define TRIGGER_CALIBRATE	0x04
#define JOYSTICK_CALIBRATE	0x04
#define GYRO_CALIBRATE		0x06

enum cal_device_type {
	CALDEV_GYROSCOPE = 0x01,
	CALDEV_JOYSTICK,
	CALDEV_TRIGGER,
	CALDEV_JOY_TRIGGER,
};

enum cal_enable {
	CAL_UNKNOWN,
	CAL_START,
	CAL_STOP,
};

static const char *const cal_enabled_text[] = {
	[CAL_UNKNOWN] = "unknown",
	[CAL_START] = "start",
	[CAL_STOP] = "stop",
};

enum cal_status_index {
	CAL_STAT_UNKNOWN,
	CAL_STAT_SUCCESS,
	CAL_STAT_FAILURE,
};

static const char *const cal_status_text[] = {
	[CAL_STAT_UNKNOWN] = "unknown",
	[CAL_STAT_SUCCESS] = "success",
	[CAL_STAT_FAILURE] = "failure",
};

enum rgb_config_index {
	LIGHT_CFG_ALL = 0x01,
	LIGHT_MODE_SEL,
	LIGHT_PROFILE_SEL,
	USR_LIGHT_PROFILE_1,
	USR_LIGHT_PROFILE_2,
	USR_LIGHT_PROFILE_3,
};

enum rgb_mode_index {
	RGB_MODE_UNKNOWN,
	RGB_MODE_DYNAMIC,
	RGB_MODE_CUSTOM,
};

static const char *const rgb_mode_text[] = {
	[RGB_MODE_UNKNOWN] = "unknown",
	[RGB_MODE_DYNAMIC] = "dynamic",
	[RGB_MODE_CUSTOM] = "custom",
};

enum rgb_effect_index {
	RGB_EFFECT_MONO,
	RGB_EFFECT_BREATHE,
	RGB_EFFECT_CHROMA,
	RGB_EFFECT_RAINBOW,
};

static const char *const rgb_effect_text[] = {
	[RGB_EFFECT_MONO] = "monocolor",
	[RGB_EFFECT_BREATHE] = "breathe",
	[RGB_EFFECT_CHROMA] = "chroma",
	[RGB_EFFECT_RAINBOW] = "rainbow",
};

enum device_status_index {
	GET_CAL_STATUS = 0x02,
	GET_UPGRADE_STATUS,
	GET_MACRO_REC_STATUS,
	GET_HOTKEY_TRIGG_STATUS,
};

enum os_mode_cfg_index {
	SET_OS_MODE = 0x09,
	GET_OS_MODE,
};

enum os_mode_type_index {
	OS_UNKNOWN,
	WINDOWS,
	LINUX,
};

static const char *const os_mode_text[] = {
	[OS_UNKNOWN] = "unknown",
	[WINDOWS] = "windows",
	[LINUX] = "linux",
};

static bool hid_go_cmd_matches(const struct hid_go_cmd *cmd,
			       const struct command_report *rep)
{
	if ((cmd->match & CMD_MATCH_ID) && rep->id != cmd->id)
		return false;

	if ((cmd->match & CMD_MATCH_CMD) && rep->cmd != cmd->command)
		return false;

	if ((cmd->match & CMD_MATCH_SUB) && rep->sub_cmd != cmd->sub_command)
		return false;

	if ((cmd->match & CMD_MATCH_DEV) && rep->device_type != cmd->device)
		return false;

	return true;
}

static void hid_go_cmd_arm(struct go_cfg_drvdata *drvdata, u8 id, u8 command,
			   u8 sub_command, u8 device, unsigned int match)
{
	guard(spinlock_irqsave)(&drvdata->cmd.lock);

	reinit_completion(&drvdata->cmd.done);
	drvdata->cmd.pending = true;
	drvdata->cmd.match = match;
	drvdata->cmd.id = id;
	drvdata->cmd.command = command;
	drvdata->cmd.sub_command = sub_command;
	drvdata->cmd.device = device;
}

static void hid_go_cmd_consume(struct go_cfg_drvdata *drvdata,
			     const struct command_report *cmd_rep, int result)
{
	guard(spinlock_irqsave)(&drvdata->cmd.lock);

	if (drvdata->cmd.pending && hid_go_cmd_matches(&drvdata->cmd, cmd_rep)) {
		drvdata->cmd.pending = false;
		drvdata->cmd.result = result;
		complete(&drvdata->cmd.done);
	}
}

static int hid_go_cmd_finish(struct go_cfg_drvdata *drvdata, long wait_result)
{
	guard(spinlock_irqsave)(&drvdata->cmd.lock);

	if (wait_result <= 0) {
		drvdata->cmd.pending = false;
		return wait_result < 0 ? wait_result : -ETIMEDOUT;
	}

	return drvdata->cmd.result;
}

static int hid_go_cmd_cancel(struct go_cfg_drvdata *drvdata, int result)
{
	guard(spinlock_irqsave)(&drvdata->cmd.lock);

	drvdata->cmd.pending = false;
	return result;
}

static int hid_go_send_output_report(struct hid_device *hdev, u8 *packet)
{
	int ret;

	ret = hid_hw_output_report(hdev, packet, GO_PACKET_SIZE);
	if (ret < 0)
		return ret;
	return ret == GO_PACKET_SIZE ? 0 : -EINVAL;
}

static int hid_go_version_event(struct go_cfg_drvdata *drvdata,
		     struct command_report *cmd_rep)
{
	switch (cmd_rep->sub_cmd) {
	case PRODUCT_VERSION:
		switch (cmd_rep->device_type) {
		case USB_MCU:
			drvdata->mcu_version_product =
				get_unaligned_be32(cmd_rep->data);
			return 0;
		case TX_DONGLE:
			drvdata->tx_dongle_version_product =
				get_unaligned_be32(cmd_rep->data);
			return 0;
		case LEFT_CONTROLLER:
			drvdata->gp_left_version_product =
				get_unaligned_be32(cmd_rep->data);
			return 0;
		case RIGHT_CONTROLLER:
			drvdata->gp_right_version_product =
				get_unaligned_be32(cmd_rep->data);
			return 0;
		default:
			return -EINVAL;
		}
	case PROTOCOL_VERSION:
		switch (cmd_rep->device_type) {
		case USB_MCU:
			drvdata->mcu_version_protocol =
				get_unaligned_be32(cmd_rep->data);
			return 0;
		case TX_DONGLE:
			drvdata->tx_dongle_version_protocol =
				get_unaligned_be32(cmd_rep->data);
			return 0;
		case LEFT_CONTROLLER:
			drvdata->gp_left_version_protocol =
				get_unaligned_be32(cmd_rep->data);
			return 0;
		case RIGHT_CONTROLLER:
			drvdata->gp_right_version_protocol =
				get_unaligned_be32(cmd_rep->data);
			return 0;
		default:
			return -EINVAL;
		}
	case FIRMWARE_VERSION:
		switch (cmd_rep->device_type) {
		case USB_MCU:
			drvdata->mcu_version_firmware =
				get_unaligned_be32(cmd_rep->data);
			return 0;
		case TX_DONGLE:
			drvdata->tx_dongle_version_firmware =
				get_unaligned_be32(cmd_rep->data);
			return 0;
		case LEFT_CONTROLLER:
			drvdata->gp_left_version_firmware =
				get_unaligned_be32(cmd_rep->data);
			return 0;
		case RIGHT_CONTROLLER:
			drvdata->gp_right_version_firmware =
				get_unaligned_be32(cmd_rep->data);
			return 0;
		default:
			return -EINVAL;
		}
	case HARDWARE_VERSION:
		switch (cmd_rep->device_type) {
		case USB_MCU:
			drvdata->mcu_version_hardware =
				get_unaligned_be32(cmd_rep->data);
			return 0;
		case TX_DONGLE:
			drvdata->tx_dongle_version_hardware =
				get_unaligned_be32(cmd_rep->data);
			return 0;
		case LEFT_CONTROLLER:
			drvdata->gp_left_version_hardware =
				get_unaligned_be32(cmd_rep->data);
			return 0;
		case RIGHT_CONTROLLER:
			drvdata->gp_right_version_hardware =
				get_unaligned_be32(cmd_rep->data);
			return 0;
		default:
			return -EINVAL;
		}
	case HARDWARE_GENERATION:
		switch (cmd_rep->device_type) {
		case USB_MCU:
			drvdata->mcu_version_gen = cmd_rep->data[0];
			return 0;
		case TX_DONGLE:
			drvdata->tx_dongle_version_gen = cmd_rep->data[0];
			return 0;
		case LEFT_CONTROLLER:
			drvdata->gp_left_version_gen = cmd_rep->data[0];
			return 0;
		case RIGHT_CONTROLLER:
			drvdata->gp_right_version_gen = cmd_rep->data[0];
			return 0;
		default:
			return -EINVAL;
		}
	default:
		return -EINVAL;
	}
}

static int hid_go_feature_status_event(struct go_cfg_drvdata *drvdata,
		     struct command_report *cmd_rep)
{
	switch (cmd_rep->sub_cmd) {
	case FEATURE_RESET_GAMEPAD:
		return 0;
	case FEATURE_IMU_ENABLE:
		switch (cmd_rep->device_type) {
		case LEFT_CONTROLLER:
			drvdata->imu_left_sensor_en = cmd_rep->data[0];
			return 0;
		case RIGHT_CONTROLLER:
			drvdata->imu_right_sensor_en = cmd_rep->data[0];
			return 0;
		default:
			return -EINVAL;
		}
	case FEATURE_IMU_BYPASS:
		switch (cmd_rep->device_type) {
		case LEFT_CONTROLLER:
			drvdata->imu_left_bypass_en = cmd_rep->data[0];
			return 0;
		case RIGHT_CONTROLLER:
			drvdata->imu_right_bypass_en = cmd_rep->data[0];
			return 0;
		default:
			return -EINVAL;
		}
		break;
	case FEATURE_LIGHT_ENABLE:
		drvdata->rgb_en = cmd_rep->data[0];
		return 0;
	case FEATURE_AUTO_SLEEP_TIME:
		switch (cmd_rep->device_type) {
		case LEFT_CONTROLLER:
			drvdata->gp_left_auto_sleep_time = cmd_rep->data[0];
			return 0;
		case RIGHT_CONTROLLER:
			drvdata->gp_right_auto_sleep_time = cmd_rep->data[0];
			return 0;
		default:
			return -EINVAL;
		}
		break;
	case FEATURE_TOUCHPAD_ENABLE:
		drvdata->tp_en = cmd_rep->data[0];
		return 0;
	case FEATURE_GAMEPAD_MODE:
		drvdata->gp_mode = cmd_rep->data[0];
		return 0;
	case FEATURE_FPS_SWITCH_STATUS:
		drvdata->fps_mode = cmd_rep->data[0];
		return 0;
	default:
		return -EINVAL;
	}
}

static int hid_go_motor_event(struct go_cfg_drvdata *drvdata,
		     struct command_report *cmd_rep)
{
	switch (cmd_rep->sub_cmd) {
	case MOTOR_CFG_ALL:
		return -EINVAL;
	case MOTOR_INTENSITY:
		drvdata->gp_rumble_intensity = cmd_rep->data[0];
		return 0;
	case VIBRATION_NOTIFY_ENABLE:
		switch (cmd_rep->device_type) {
		case LEFT_CONTROLLER:
			drvdata->gp_left_notify_en = cmd_rep->data[0];
			return 0;
		case RIGHT_CONTROLLER:
			drvdata->gp_right_notify_en = cmd_rep->data[0];
			return 0;
		default:
			return -EINVAL;
		}
		break;
	case RUMBLE_MODE:
		switch (cmd_rep->device_type) {
		case LEFT_CONTROLLER:
			drvdata->gp_left_rumble_mode = cmd_rep->data[0];
			return 0;
		case RIGHT_CONTROLLER:
			drvdata->gp_right_rumble_mode = cmd_rep->data[0];
			return 0;
		default:
			return -EINVAL;
		}
	case TP_VIBRATION_ENABLE:
		drvdata->tp_vibration_en = cmd_rep->data[0];
		return 0;
	case TP_VIBRATION_INTENSITY:
		drvdata->tp_vibration_intensity = cmd_rep->data[0];
		return 0;
	}
	return -EINVAL;
}

static int hid_go_fps_dpi_event(struct go_cfg_drvdata *drvdata,
		     struct command_report *cmd_rep)
{
	if (cmd_rep->sub_cmd != FPS_MODE_DPI)
		return -EINVAL;

	drvdata->mouse_dpi = get_unaligned_le32(cmd_rep->data);

	return 0;
}

static int hid_go_light_event(struct go_cfg_drvdata *drvdata,
		     struct command_report *cmd_rep)
{
	struct led_classdev_mc *mc_cdev;

	switch (cmd_rep->sub_cmd) {
	case LIGHT_MODE_SEL:
		drvdata->rgb_mode = cmd_rep->data[0];
		return 0;
	case LIGHT_PROFILE_SEL:
		drvdata->rgb_profile = cmd_rep->data[0];
		return 0;
	case USR_LIGHT_PROFILE_1:
	case USR_LIGHT_PROFILE_2:
	case USR_LIGHT_PROFILE_3:
		mc_cdev = &drvdata->led_mc;
		drvdata->rgb_effect = cmd_rep->data[0];
		mc_cdev->subled_info[0].intensity = cmd_rep->data[1];
		mc_cdev->subled_info[1].intensity = cmd_rep->data[2];
		mc_cdev->subled_info[2].intensity = cmd_rep->data[3];
		drvdata->led_mc.led_cdev.brightness = cmd_rep->data[4];
		drvdata->rgb_speed = 100 - cmd_rep->data[5];
		return 0;
	default:
		return -EINVAL;
	}
}

static int hid_go_device_status_event(struct go_cfg_drvdata *drvdata,
		     struct command_report *cmd_rep)
{
	u8 status = cmd_rep->data[1];

	if (status > CAL_STAT_FAILURE)
		status = CAL_STAT_FAILURE;

	switch (cmd_rep->device_type) {
	case LEFT_CONTROLLER:
		switch (cmd_rep->data[0]) {
		case CALDEV_GYROSCOPE:
			drvdata->gp_left_gyro_cal_status = status;
			return 0;
		case CALDEV_JOYSTICK:
			drvdata->gp_left_joy_cal_status = status;
			return 0;
		case CALDEV_TRIGGER:
			drvdata->gp_left_trigg_cal_status = status;
			return 0;
		default:
			return -EINVAL;
		}
		break;
	case RIGHT_CONTROLLER:
		switch (cmd_rep->data[0]) {
		case CALDEV_GYROSCOPE:
			drvdata->gp_right_gyro_cal_status = status;
			return 0;
		case CALDEV_JOYSTICK:
			drvdata->gp_right_joy_cal_status = status;
			return 0;
		case CALDEV_TRIGGER:
			drvdata->gp_right_trigg_cal_status = status;
			return 0;
		default:
			return -EINVAL;
		}
		break;
	default:
		return -EINVAL;
	}
}

static int hid_go_os_mode_cfg_event(struct go_cfg_drvdata *drvdata,
		     struct command_report *cmd_rep)
{
	switch (cmd_rep->sub_cmd) {
	case SET_OS_MODE:
		if (cmd_rep->data[0] != 1)
			return -EIO;
		return 0;
	case GET_OS_MODE:
		drvdata->os_mode = cmd_rep->data[0];
		return 0;
	default:
		return -EINVAL;
	}
}

static int hid_go_set_event_return(struct command_report *cmd_rep)
{
	if (cmd_rep->data[0] != 0)
		return -EIO;

	return 0;
}

static int hid_go_send_wait(struct hid_device *hdev, unsigned char *packet,
			    u8 id, u8 command, u8 index, enum dev_type device,
			    unsigned int match, unsigned int timeout_ms);

static int hid_go_legacy_ack(const struct command_report *cmd_rep);

/*
 * Legacy (2023) Legion Go config protocol. Output frames carry a length
 * byte at [1] counting [1] through the trailing sequence byte, and input
 * frames identify replies by that length byte, which always terminates in
 * 0x01. Success is reported by the status byte at [5], not by the result
 * byte.
 */
#define GO_LEGACY_TIMEOUT_MS		500
#define GO_LEGACY_RETRIES		3

enum legacy_command_id {
	LEGACY_RESET			= 0x05,
	LEGACY_GET_AUTO_SLEEP_TIME	= 0x32,
	LEGACY_SET_AUTO_SLEEP_TIME	= 0x33,
	LEGACY_GYRO_CAL			= 0x41,
	LEGACY_GYRO_CAL_STOP		= 0x42,
	LEGACY_CAL			= 0x55,
	LEGACY_CAL_STOP			= 0x56,
	LEGACY_VIBRATION		= 0x67,
	LEGACY_LAYOUT			= 0x69,
	LEGACY_GYRO			= 0x6a,
	LEGACY_TOUCHPAD			= 0x6b,
	LEGACY_FPS_SWITCH		= 0x6d,
	LEGACY_FPS_MODE			= 0x6e,
	LEGACY_RGB_ENABLE		= 0x70,
	LEGACY_RGB_PROFILE		= 0x71,
	LEGACY_RGB_SET			= 0x72,
	LEGACY_RGB_QUICK		= 0x73,
	LEGACY_DPI			= 0x68,
	LEGACY_DEVICE_STATE		= 0x74,
	LEGACY_TRACKPAD			= 0x76,
	LEGACY_VERSION			= 0x79,
	LEGACY_TRIGGER_DZ		= 0x85,
};

enum legacy_input_id {
	LEGACY_EVT_GYRO_CAL_DONE	= 0x43,
	LEGACY_EVT_CAL_DONE		= 0x57,
	LEGACY_EVT_DEVICE_STATE		= 0x74,
};

enum legacy_error {
	LEGACY_ERR_NOT_ACTIVE		= 0x02,
	LEGACY_ERR_WRONG_DEVICE		= 0x03,
	LEGACY_ERR_VALUE_REJECTED	= 0x04,
	LEGACY_ERR_CAL_STOP		= 0x05,
};

static int hid_go_legacy_errno(u8 code)
{
	switch (code) {
	case LEGACY_ERR_VALUE_REJECTED:
		return -EINVAL;
	default:
		return -EIO;
	}
}

#define GO_LEGACY_RESET_SETTLE_MS	8000

static void hid_go_legacy_cfg_setup(struct go_cfg_drvdata *drvdata);

/*
 * Send a legacy config command and wait for its reply. The device byte is
 * part of the content for this protocol, so matching defaults to the
 * command and subID; callers add CMD_MATCH_DEV when the reply echo is
 * dependable. Replies share the endpoint with the periodic state event and
 * can be missed, so retry like the vendor stack.
 */
static int hid_go_legacy_request(struct hid_device *hdev, u8 id, u8 sub_id,
				 const u8 *content, size_t len,
				 u8 arm_device, unsigned int extra_match)
{
	unsigned int off = 3 + (sub_id ? 1 : 0);

	unsigned char *dmabuf __free(kfree) = NULL;
	unsigned int match;
	int ret, try;

	if (off + len + 1 > GO_PACKET_SIZE)
		return -EINVAL;

	dmabuf = kzalloc(GO_PACKET_SIZE, GFP_KERNEL);
	if (!dmabuf)
		return -ENOMEM;

	dmabuf[0] = GO_OUTPUT_REPORT_ID;
	dmabuf[1] = off + len;
	dmabuf[2] = id;
	if (sub_id)
		dmabuf[3] = sub_id;
	if (len)
		memcpy(dmabuf + off, content, len);
	dmabuf[off + len] = 0x01;

	match = CMD_MATCH_CMD | (sub_id ? CMD_MATCH_SUB : 0) | extra_match;

	for (try = 0; try < GO_LEGACY_RETRIES; try++) {
		ret = hid_go_send_wait(hdev, dmabuf, 0, id, sub_id, arm_device,
				       match, GO_LEGACY_TIMEOUT_MS);
		if (ret != -ETIMEDOUT)
			return ret;
	}

	return ret;
}

/*
 * Boot-time state reads are best effort: a failure is logged and the
 * matching attribute reports -ENODEV until a read succeeds.
 */
static void hid_go_legacy_get_warn(struct go_cfg_drvdata *drvdata, u8 id,
				   u8 sub_id, u8 dev,
				   unsigned int extra_match,
				   const char *what)
{
	int ret;

	ret = hid_go_legacy_request(drvdata->hdev, id, sub_id, &dev,
				    sizeof(dev), dev, extra_match);
	if (ret)
		dev_err(&drvdata->hdev->dev,
			"Failed to retrieve legacy %s from device %u: %i\n",
			what, dev, ret);
}

/*
 * Tracks which legacy features have been initialized from the device so a
 * failed setup query surfaces as an error instead of a stale value.
 */
enum legacy_feature {
	LFEAT_AUTO_SLEEP_LEFT,
	LFEAT_AUTO_SLEEP_RIGHT,
	LFEAT_ABXY,
	LFEAT_LEGION,
	LFEAT_GYRO_LEFT,
	LFEAT_GYRO_RIGHT,
	LFEAT_SENSOR_DATA_LEFT,
	LFEAT_SENSOR_DATA_RIGHT,
	LFEAT_TOUCHPAD,
	LFEAT_DPI,
	LFEAT_DPI_LIST,
	LFEAT_RGB_EN,
	LFEAT_RGB_QUICK_EN,
	LFEAT_RGB_PROFILE,
	LFEAT_RGB_QUICK,
	LFEAT_TRIGG_DZ_LEFT,
	LFEAT_TRIGG_DZ_RIGHT,
	LFEAT_CAL_LEFT,
	LFEAT_CAL_RIGHT,
	LFEAT_FPS_SWITCH,
	LFEAT_FPS_MODE,
	LFEAT_BATTERY_LEFT,
	LFEAT_BATTERY_RIGHT,
	LFEAT_LINK_LEFT,
	LFEAT_LINK_RIGHT,
	LFEAT_GYRO_CAL_LEFT,
	LFEAT_GYRO_CAL_RIGHT,
};

static int hid_go_legacy_gyro_cal_done_event(struct go_cfg_drvdata *drvdata,
					     struct command_report *cmd_rep
					     __maybe_unused)
{
	int dev;

	for (dev = LEFT_CONTROLLER; dev <= RIGHT_CONTROLLER; dev++) {
		if (!test_bit(dev == LEFT_CONTROLLER ? LFEAT_GYRO_CAL_LEFT :
						      LFEAT_GYRO_CAL_RIGHT,
			      &drvdata->legacy_features))
			continue;

		drvdata->legacy_gyro_cal_state[dev] = 0;
	}

	sysfs_notify(&drvdata->hdev->dev.kobj, "left_gamepad",
		     "calibrate_gyro");
	sysfs_notify(&drvdata->hdev->dev.kobj, "right_gamepad",
		     "calibrate_gyro");

	return 0;
}

static int hid_go_legacy_device_state_event(struct go_cfg_drvdata *drvdata,
					    struct command_report *cmd_rep)
{
	int dev;

	/* Command reply: subID 02, no content echo, trailing byte. */
	if (cmd_rep->sub_cmd == 0x02) {
		if (cmd_rep->id < 6)
			return -EBADMSG;

		drvdata->legacy_link[LEFT_CONTROLLER] = cmd_rep->data[0];
		drvdata->legacy_link[RIGHT_CONTROLLER] = cmd_rep->data[1];
		set_bit(LFEAT_LINK_LEFT, &drvdata->legacy_features);
		set_bit(LFEAT_LINK_RIGHT, &drvdata->legacy_features);
		return 0;
	}

	/* Periodic state event (len 0x3c): battery and link fields. */
	if (cmd_rep->id < 14)
		return -EBADMSG;

	drvdata->legacy_battery[LEFT_CONTROLLER] = cmd_rep->data[0];
	drvdata->legacy_battery_state[LEFT_CONTROLLER] = cmd_rep->data[1];
	drvdata->legacy_battery[RIGHT_CONTROLLER] = cmd_rep->data[2];
	drvdata->legacy_battery_state[RIGHT_CONTROLLER] = cmd_rep->data[3];
	drvdata->legacy_link[LEFT_CONTROLLER] = cmd_rep->data[7];
	drvdata->legacy_link[RIGHT_CONTROLLER] = cmd_rep->data[8];

	for (dev = LEFT_CONTROLLER; dev <= RIGHT_CONTROLLER; dev++) {
		set_bit(dev == LEFT_CONTROLLER ? LFEAT_BATTERY_LEFT :
						LFEAT_BATTERY_RIGHT,
			&drvdata->legacy_features);
		set_bit(dev == LEFT_CONTROLLER ? LFEAT_LINK_LEFT :
						LFEAT_LINK_RIGHT,
			&drvdata->legacy_features);
	}

	return 0;
}

static int hid_go_legacy_fps_event(struct go_cfg_drvdata *drvdata,
				   struct command_report *cmd_rep)
{
	if (cmd_rep->id < 6)
		return -EBADMSG;

	switch (cmd_rep->sub_cmd) {
	case 0x01:
		if (cmd_rep->cmd == LEGACY_FPS_SWITCH)
			drvdata->legacy_fps_switch = cmd_rep->data[0];
		else
			drvdata->legacy_fps_mode = cmd_rep->data[0];

		set_bit(cmd_rep->cmd == LEGACY_FPS_SWITCH ? LFEAT_FPS_SWITCH :
							LFEAT_FPS_MODE,
			&drvdata->legacy_features);
		return 0;
	default:
		return hid_go_legacy_ack(cmd_rep); /* SET acks */
	}
}

static const char *const legacy_cal_state_text[] = {
	[0] = "idle",
	[1] = "calibrating",
};

static const char *const legacy_cal_mode_text[] = {
	"stick_and_trigger",
	"stick",
	"trigger",
};

static int hid_go_legacy_cal_done_event(struct go_cfg_drvdata *drvdata,
					struct command_report *cmd_rep
					__maybe_unused)
{
	int dev;

	for (dev = LEFT_CONTROLLER; dev <= RIGHT_CONTROLLER; dev++) {
		if (!test_bit(dev == LEFT_CONTROLLER ? LFEAT_CAL_LEFT :
					      LFEAT_CAL_RIGHT,
			      &drvdata->legacy_features))
			continue;

		drvdata->legacy_cal_state[dev] = 0;
	}

	drvdata->legacy_cal_mode = 0;

	sysfs_notify(&drvdata->hdev->dev.kobj, "left_gamepad",
		     "calibrate_stick");
	sysfs_notify(&drvdata->hdev->dev.kobj, "right_gamepad",
		     "calibrate_stick");

	return 0;
}

static int hid_go_legacy_trigg_dz_event(struct go_cfg_drvdata *drvdata,
					struct command_report *cmd_rep)
{
	u8 dev = cmd_rep->device_type;

	if (cmd_rep->sub_cmd != 0x02)
		return hid_go_legacy_ack(cmd_rep);

	if (cmd_rep->id < 7)
		return -EBADMSG;

	if (dev < LEFT_CONTROLLER || dev > RIGHT_CONTROLLER)
		return -EINVAL;

	drvdata->legacy_trigg_dz[dev] = cmd_rep->data[0];
	drvdata->legacy_trigg_margin[dev] = cmd_rep->data[1];
	set_bit(dev == LEFT_CONTROLLER ? LFEAT_TRIGG_DZ_LEFT :
				      LFEAT_TRIGG_DZ_RIGHT,
			&drvdata->legacy_features);

	return 0;
}

static int hid_go_legacy_rgb_enable_event(struct go_cfg_drvdata *drvdata,
					  struct command_report *cmd_rep)
{
	if (cmd_rep->id < 6)
		return -EBADMSG;

	switch (cmd_rep->sub_cmd) {
	case 0x01:
		drvdata->legacy_rgb_en = cmd_rep->data[0];
		set_bit(LFEAT_RGB_EN, &drvdata->legacy_features);
		return 0;
	case 0x04:
		drvdata->legacy_rgb_quick_en = cmd_rep->data[0];
		set_bit(LFEAT_RGB_QUICK_EN, &drvdata->legacy_features);
		return 0;
	default:
		return hid_go_legacy_ack(cmd_rep); /* SET acks */
	}
}

static int hid_go_legacy_rgb_profile_event(struct go_cfg_drvdata *drvdata,
					   struct command_report *cmd_rep)
{
	if (cmd_rep->id < 12)
		return -EBADMSG;

	/* [5..11] = effect, r, g, b, brightness, speed, profile */
	drvdata->rgb_effect = cmd_rep->data[0];
	drvdata->led_mc.subled_info[0].intensity = cmd_rep->data[1];
	drvdata->led_mc.subled_info[1].intensity = cmd_rep->data[2];
	drvdata->led_mc.subled_info[2].intensity = cmd_rep->data[3];
	drvdata->led_mc.led_cdev.brightness = cmd_rep->data[4];
	drvdata->rgb_speed = cmd_rep->data[5];
	drvdata->rgb_profile = cmd_rep->data[6];
	set_bit(LFEAT_RGB_PROFILE, &drvdata->legacy_features);

	return 0;
}

static int hid_go_legacy_rgb_quick_event(struct go_cfg_drvdata *drvdata,
					 struct command_report *cmd_rep)
{
	if (cmd_rep->id < 6)
		return -EBADMSG;

	switch (cmd_rep->sub_cmd) {
	case 0x01:
		drvdata->legacy_rgb_quick_id = cmd_rep->data[0];
		set_bit(LFEAT_RGB_QUICK, &drvdata->legacy_features);
		return 0;
	default:
		return hid_go_legacy_ack(cmd_rep); /* SET acks */
	}
}

static int hid_go_legacy_reset_event(struct go_cfg_drvdata *drvdata,
				     struct command_report *cmd_rep)
{
	if (cmd_rep->id < 5)
		return -EBADMSG;

	/* Pads ack with the normal 6-byte frame, RX/dongle with a 5-byte
	 * frame; the status byte sits at [5] in both.
	 */
	if (cmd_rep->data[0] == 0x01)
		return 0;

	return hid_go_legacy_errno(cmd_rep->data[0]);
}

/* Content: device, effect, r, g, b, brightness, speed, profile */
static int legacy_rgb_set_profile(struct go_cfg_drvdata *drvdata, u8 effect,
				  enum led_brightness brightness)
{
	u8 content[8] = { UNSPECIFIED, effect,
			  drvdata->led_mc.subled_info[0].intensity,
			  drvdata->led_mc.subled_info[1].intensity,
			  drvdata->led_mc.subled_info[2].intensity,
			  brightness,
			  drvdata->rgb_speed,
			  drvdata->rgb_profile };

	return hid_go_legacy_request(drvdata->hdev, LEGACY_RGB_SET, 0x01,
				     content, sizeof(content), 0, 0);
}

static int hid_go_legacy_dpi_event(struct go_cfg_drvdata *drvdata,
				   struct command_report *cmd_rep)
{
	int i;

	switch (cmd_rep->sub_cmd) {
	case 0x01:
		if (cmd_rep->id < 9)
			return -EBADMSG;
		drvdata->legacy_dpi_current =
			get_unaligned_be32(&cmd_rep->data[0]);
		set_bit(LFEAT_DPI, &drvdata->legacy_features);
		return 0;
	case 0x02:
		if (cmd_rep->id < 21)
			return -EBADMSG;
		for (i = 0; i < ARRAY_SIZE(drvdata->legacy_dpi_values); i++)
			drvdata->legacy_dpi_values[i] =
				get_unaligned_be32(&cmd_rep->data[4 * i]);
		set_bit(LFEAT_DPI_LIST, &drvdata->legacy_features);
		return 0;
	default:
		return hid_go_legacy_ack(cmd_rep); /* SET acks */
	}
}

static int hid_go_legacy_touchpad_event(struct go_cfg_drvdata *drvdata,
					struct command_report *cmd_rep)
{
	if (cmd_rep->id < 6)
		return -EBADMSG;

	switch (cmd_rep->sub_cmd) {
	case 0x01:
		drvdata->legacy_touchpad = cmd_rep->data[0];
		set_bit(LFEAT_TOUCHPAD, &drvdata->legacy_features);
		return 0;
	default:
		return hid_go_legacy_ack(cmd_rep); /* SET acks */
	}
}

static int hid_go_legacy_gyro_event(struct go_cfg_drvdata *drvdata,
				    struct command_report *cmd_rep)
{
	u8 dev = cmd_rep->device_type;

	if (cmd_rep->id < 6)
		return -EBADMSG;

	if (dev < LEFT_CONTROLLER || dev > RIGHT_CONTROLLER)
		return hid_go_legacy_ack(cmd_rep);

	switch (cmd_rep->sub_cmd) {
	case 0x01:
		drvdata->legacy_gyro_status[dev] = cmd_rep->data[0];
		set_bit(dev == LEFT_CONTROLLER ? LFEAT_GYRO_LEFT :
					      LFEAT_GYRO_RIGHT,
				&drvdata->legacy_features);
		return 0;
	case 0x08:
		drvdata->legacy_sensor_data[dev] = cmd_rep->data[0];
		set_bit(dev == LEFT_CONTROLLER ? LFEAT_SENSOR_DATA_LEFT :
					      LFEAT_SENSOR_DATA_RIGHT,
				&drvdata->legacy_features);
		return 0;
	default:
		return hid_go_legacy_ack(cmd_rep); /* SET acks */
	}
}

static int hid_go_legacy_layout_event(struct go_cfg_drvdata *drvdata,
				      struct command_report *cmd_rep)
{
	if (cmd_rep->id < 6)
		return -EBADMSG;

	switch (cmd_rep->sub_cmd) {
	case 0x01:
		drvdata->legacy_abxy_mode = cmd_rep->data[0];
		set_bit(LFEAT_ABXY, &drvdata->legacy_features);
		return 0;
	case 0x03:
		drvdata->legacy_legion_mode = cmd_rep->data[0];
		set_bit(LFEAT_LEGION, &drvdata->legacy_features);
		return 0;
	default:
		return hid_go_legacy_ack(cmd_rep); /* SET acks */
	}
}

static int hid_go_legacy_auto_sleep_event(struct go_cfg_drvdata *drvdata,
					  struct command_report *cmd_rep)
{
	if (cmd_rep->id < 6)
		return -EBADMSG;

	switch (cmd_rep->device_type) {
	case LEFT_CONTROLLER:
		drvdata->gp_left_auto_sleep_time = cmd_rep->data[0];
		set_bit(LFEAT_AUTO_SLEEP_LEFT, &drvdata->legacy_features);
		return 0;
	case RIGHT_CONTROLLER:
		drvdata->gp_right_auto_sleep_time = cmd_rep->data[0];
		set_bit(LFEAT_AUTO_SLEEP_RIGHT, &drvdata->legacy_features);
		return 0;
	default:
		return -EINVAL;
	}
}

enum legacy_version_index {
	LEGACY_VER_PRODUCT,
	LEGACY_VER_PROTOCOL,
	LEGACY_VER_FIRMWARE,
};

static int hid_go_legacy_version_event(struct go_cfg_drvdata *drvdata,
				       struct command_report *cmd_rep)
{
	u8 dev = cmd_rep->device_type;

	if (cmd_rep->id < 0x15)
		return -EBADMSG;

	if (dev < USB_MCU || dev > RIGHT_CONTROLLER)
		return -EINVAL;

	/* Reply layout: [4] echo, [6..8] product LE24, [9..11] protocol
	 * LE24, [13..16] firmware LE32, [17..20] opaque.
	 */
	drvdata->legacy_version[dev][LEGACY_VER_PRODUCT] =
		get_unaligned_le24(&cmd_rep->data[1]);
	drvdata->legacy_version[dev][LEGACY_VER_PROTOCOL] =
		get_unaligned_le24(&cmd_rep->data[4]);
	drvdata->legacy_version[dev][LEGACY_VER_FIRMWARE] =
		get_unaligned_le32(&cmd_rep->data[8]);
	/* Pair with the acquire in the attribute show paths. */
	smp_store_release(&drvdata->legacy_version_ready[dev], true);

	return 0;
}

/*
 * Classify a legacy SET ack. A success frame is six bytes with status 0x01
 * at [5]. Fail frames are longer and carry an error code at [len - 1].
 */
static int hid_go_legacy_ack(const struct command_report *cmd_rep)
{
	int len = cmd_rep->id;

	if (len < 6 || len >= GO_PACKET_SIZE)
		return -EBADMSG;

	if (cmd_rep->data[0] == 0x01)
		return 0;

	return hid_go_legacy_errno(cmd_rep->data[len - 6]);
}

static int hid_go_legacy_raw_event(struct go_cfg_drvdata *drvdata,
				   struct command_report *cmd_rep)
{
	switch (cmd_rep->cmd) {
	case LEGACY_EVT_CAL_DONE:
		return hid_go_legacy_cal_done_event(drvdata, cmd_rep);
	case LEGACY_EVT_GYRO_CAL_DONE:
		return hid_go_legacy_gyro_cal_done_event(drvdata, cmd_rep);
	case LEGACY_EVT_DEVICE_STATE:
		return hid_go_legacy_device_state_event(drvdata, cmd_rep);
	case LEGACY_GET_AUTO_SLEEP_TIME:
		return hid_go_legacy_auto_sleep_event(drvdata, cmd_rep);
	case LEGACY_RESET:
		return hid_go_legacy_reset_event(drvdata, cmd_rep);
	case LEGACY_DPI:
		return hid_go_legacy_dpi_event(drvdata, cmd_rep);
	case LEGACY_FPS_MODE:
	case LEGACY_FPS_SWITCH:
		return hid_go_legacy_fps_event(drvdata, cmd_rep);
	case LEGACY_GYRO:
		return hid_go_legacy_gyro_event(drvdata, cmd_rep);
	case LEGACY_TOUCHPAD:
		return hid_go_legacy_touchpad_event(drvdata, cmd_rep);
	case LEGACY_TRIGGER_DZ:
		return hid_go_legacy_trigg_dz_event(drvdata, cmd_rep);
	case LEGACY_LAYOUT:
		return hid_go_legacy_layout_event(drvdata, cmd_rep);
	case LEGACY_RGB_ENABLE:
		return hid_go_legacy_rgb_enable_event(drvdata, cmd_rep);
	case LEGACY_RGB_PROFILE:
		return hid_go_legacy_rgb_profile_event(drvdata, cmd_rep);
	case LEGACY_RGB_QUICK:
		return hid_go_legacy_rgb_quick_event(drvdata, cmd_rep);
	case LEGACY_VERSION:
		return hid_go_legacy_version_event(drvdata, cmd_rep);
	default:
		return hid_go_legacy_ack(cmd_rep);
	}
}

/*
 * The config interface is the one exposing the vendor 0xFFA0 usage page
 * with an output report id 0x05. This holds for both hardware generations
 * and does not depend on endpoint numbering.
 */
static bool hid_go_is_config_iface(struct hid_device *hdev)
{
	struct hid_report *report;
	int i;

	list_for_each_entry(report, &hdev->report_enum[HID_OUTPUT_REPORT].report_list,
			    list) {
		if (report->id != GO_OUTPUT_REPORT_ID)
			continue;

		for (i = 0; i < report->maxfield; i++) {
			if ((report->field[i]->application >> 16) == GO_VENDOR_USAGE_PAGE)
				return true;
		}
	}

	return false;
}

static int get_endpoint_address(struct hid_device *hdev)
{
	struct usb_interface *intf = to_usb_interface(hdev->dev.parent);
	struct usb_host_endpoint *ep;

	ep = intf->cur_altsetting->endpoint;
	if (!ep)
		return -ENODEV;

	return ep->desc.bEndpointAddress;
}

static int hid_go_raw_event(struct hid_device *hdev, struct hid_report *report,
			    u8 *data, int size)
{
	struct go_cfg_drvdata *drvdata = hid_get_drvdata(hdev);
	struct command_report *cmd_rep;
	int ep, ret;

	if (!drvdata || size != GO_PACKET_SIZE || data[0] != GO_INPUT_REPORT_ID)
		goto passthrough;

	ep = get_endpoint_address(hdev);
	if (ep != GO_GP_INTF_IN)
		goto passthrough;

	cmd_rep = (struct command_report *)data;

	if (drvdata->legacy) {
		ret = hid_go_legacy_raw_event(drvdata, cmd_rep);
		goto consume;
	}

	switch (cmd_rep->id) {
	case MCU_CONFIG_DATA:
		switch (cmd_rep->cmd) {
		case GET_VERSION_DATA:
			ret = hid_go_version_event(drvdata, cmd_rep);
			break;
		case GET_FEATURE_STATUS:
			ret = hid_go_feature_status_event(drvdata, cmd_rep);
			break;
		case GET_MOTOR_CFG:
			ret = hid_go_motor_event(drvdata, cmd_rep);
			break;
		case GET_DPI_CFG:
			ret = hid_go_fps_dpi_event(drvdata, cmd_rep);
			break;
		case GET_RGB_CFG:
			ret = hid_go_light_event(drvdata, cmd_rep);
			break;
		case GET_DEVICE_STATUS:
			ret = hid_go_device_status_event(drvdata, cmd_rep);
			break;
		case SET_FEATURE_STATUS:
		case SET_MOTOR_CFG:
		case SET_DPI_CFG:
		case SET_RGB_CFG:
		case SET_TRIGGER_CFG:
		case SET_JOYSTICK_CFG:
		case SET_GYRO_CFG:
			ret = hid_go_set_event_return(cmd_rep);
			break;
		default:
			ret = -EINVAL;
			break;
		}
		break;
	case OS_MODE_DATA:
		ret = hid_go_os_mode_cfg_event(drvdata, cmd_rep);
		break;
	default:
		goto passthrough;
	}
consume:
	dev_dbg(&hdev->dev, "Rx data as raw input report: [%*ph]\n",
		GO_PACKET_SIZE, data);

	hid_go_cmd_consume(drvdata, cmd_rep, ret);
	return ret;

passthrough:
	/* Forward other HID reports so they generate events */
	hid_input_report(hdev, HID_INPUT_REPORT, data, size, 1);
	return 0;
}

static int hid_go_send_wait(struct hid_device *hdev, unsigned char *packet,
			    u8 id, u8 command, u8 index, enum dev_type device,
			    unsigned int match, unsigned int timeout_ms)
{
	struct go_cfg_drvdata *drvdata = hid_get_drvdata(hdev);
	long wait_result;
	int ret;

	if (!drvdata)
		return -ENODEV;

	guard(mutex)(&drvdata->cfg_mutex);

	hid_go_cmd_arm(drvdata, id, command, index, device, match);
	ret = hid_go_send_output_report(hdev, packet);
	if (ret)
		return hid_go_cmd_cancel(drvdata, ret);

	wait_result = wait_for_completion_interruptible_timeout(&drvdata->cmd.done,
							msecs_to_jiffies(timeout_ms));
	return hid_go_cmd_finish(drvdata, wait_result);
}

static int mcu_property_out(struct hid_device *hdev, u8 id, u8 command,
			    u8 index, enum dev_type device, u8 *data, size_t len)
{
	unsigned char *dmabuf __free(kfree) = NULL;
	u8 header[] = { GO_OUTPUT_REPORT_ID, id, command, index, device };
	size_t header_size = ARRAY_SIZE(header);
	unsigned int match = CMD_MATCH_ID | CMD_MATCH_CMD | CMD_MATCH_SUB |
			     CMD_MATCH_DEV;

	if (header_size + len > GO_PACKET_SIZE)
		return -EINVAL;

	/* We can't use a devm_alloc reusable buffer without side effects during suspend */
	dmabuf = kzalloc(GO_PACKET_SIZE, GFP_KERNEL);
	if (!dmabuf)
		return -ENOMEM;

	memcpy(dmabuf, header, header_size);
	memcpy(dmabuf + header_size, data, len);

	dev_dbg(&hdev->dev, "Send data as raw output report: [%*ph]\n",
		GO_PACKET_SIZE, dmabuf);

	return hid_go_send_wait(hdev, dmabuf, id, command, index, device, match,
				GO_COMMAND_TIMEOUT_MS);
}

static ssize_t version_show(struct device *dev, struct device_attribute *attr,
			    char *buf, enum version_data_index index,
			    enum dev_type device_type)
{
	struct go_cfg_drvdata *drvdata = hid_get_drvdata(to_hid_device(dev));
	ssize_t count = 0;
	int ret;

	ret = mcu_property_out(drvdata->hdev, MCU_CONFIG_DATA, GET_VERSION_DATA,
			       index, device_type, NULL, 0);
	if (ret)
		return ret;

	switch (index) {
	case PRODUCT_VERSION:
		switch (device_type) {
		case USB_MCU:
			count = sysfs_emit(buf, "%x\n",
					   drvdata->mcu_version_product);
			break;
		case TX_DONGLE:
			count = sysfs_emit(buf, "%x\n",
					   drvdata->tx_dongle_version_product);
			break;
		case LEFT_CONTROLLER:
			count = sysfs_emit(buf, "%x\n",
					   drvdata->gp_left_version_product);
			break;
		case RIGHT_CONTROLLER:
			count = sysfs_emit(buf, "%x\n",
					   drvdata->gp_right_version_product);
			break;
		default:
			return -EINVAL;
		}
		break;
	case PROTOCOL_VERSION:
		switch (device_type) {
		case USB_MCU:
			count = sysfs_emit(buf, "%x\n",
					   drvdata->mcu_version_protocol);
			break;
		case TX_DONGLE:
			count = sysfs_emit(buf, "%x\n",
					   drvdata->tx_dongle_version_protocol);
			break;
		case LEFT_CONTROLLER:
			count = sysfs_emit(buf, "%x\n",
					   drvdata->gp_left_version_protocol);
			break;
		case RIGHT_CONTROLLER:
			count = sysfs_emit(buf, "%x\n",
					   drvdata->gp_right_version_protocol);
			break;
		default:
			return -EINVAL;
		}
		break;
	case FIRMWARE_VERSION:
		switch (device_type) {
		case USB_MCU:
			count = sysfs_emit(buf, "%x\n",
					   drvdata->mcu_version_firmware);
			break;
		case TX_DONGLE:
			count = sysfs_emit(buf, "%x\n",
					   drvdata->tx_dongle_version_firmware);
			break;
		case LEFT_CONTROLLER:
			count = sysfs_emit(buf, "%x\n",
					   drvdata->gp_left_version_firmware);
			break;
		case RIGHT_CONTROLLER:
			count = sysfs_emit(buf, "%x\n",
					   drvdata->gp_right_version_firmware);
			break;
		default:
			return -EINVAL;
		}
		break;
	case HARDWARE_VERSION:
		switch (device_type) {
		case USB_MCU:
			count = sysfs_emit(buf, "%x\n",
					   drvdata->mcu_version_hardware);
			break;
		case TX_DONGLE:
			count = sysfs_emit(buf, "%x\n",
					   drvdata->tx_dongle_version_hardware);
			break;
		case LEFT_CONTROLLER:
			count = sysfs_emit(buf, "%x\n",
					   drvdata->gp_left_version_hardware);
			break;
		case RIGHT_CONTROLLER:
			count = sysfs_emit(buf, "%x\n",
					   drvdata->gp_right_version_hardware);
			break;
		default:
			return -EINVAL;
		}
		break;
	case HARDWARE_GENERATION:
		switch (device_type) {
		case USB_MCU:
			count = sysfs_emit(buf, "%x\n",
					   drvdata->mcu_version_gen);
			break;
		case TX_DONGLE:
			count = sysfs_emit(buf, "%x\n",
					   drvdata->tx_dongle_version_gen);
			break;
		case LEFT_CONTROLLER:
			count = sysfs_emit(buf, "%x\n",
					   drvdata->gp_left_version_gen);
			break;
		case RIGHT_CONTROLLER:
			count = sysfs_emit(buf, "%x\n",
					   drvdata->gp_right_version_gen);
			break;
		default:
			return -EINVAL;
		}
		break;
	}

	return count;
}

static ssize_t feature_status_store(struct device *dev,
				    struct device_attribute *attr,
				    const char *buf, size_t count,
				    enum feature_status_index index,
				    enum dev_type device_type)
{
	struct go_cfg_drvdata *drvdata = hid_get_drvdata(to_hid_device(dev));
	size_t size = 1;
	u8 val = 0;
	int ret;

	switch (index) {
	case FEATURE_IMU_ENABLE:
	case FEATURE_IMU_BYPASS:
	case FEATURE_LIGHT_ENABLE:
	case FEATURE_TOUCHPAD_ENABLE:
		ret = sysfs_match_string(enabled_status_text, buf);
		val = ret;
		break;
	case FEATURE_AUTO_SLEEP_TIME:
		ret = kstrtou8(buf, 10, &val);
		break;
	case FEATURE_RESET_GAMEPAD:
		ret = kstrtou8(buf, 10, &val);
		if (val != GO_GP_RESET_SUCCESS)
			return -EINVAL;
		break;
	case FEATURE_FPS_SWITCH_STATUS:
		ret = sysfs_match_string(fps_switch_text, buf);
		val = ret;
		break;
	case FEATURE_GAMEPAD_MODE:
		ret = sysfs_match_string(gamepad_mode_text, buf);
		val = ret;
		break;
	default:
		return -EINVAL;
	}

	if (ret < 0)
		return ret;

	if (!val)
		size = 0;

	ret = mcu_property_out(drvdata->hdev, MCU_CONFIG_DATA,
			       SET_FEATURE_STATUS, index, device_type, &val,
			       size);
	if (ret < 0)
		return ret;

	return count;
}

static ssize_t feature_status_show(struct device *dev,
				   struct device_attribute *attr, char *buf,
				   enum feature_status_index index,
				   enum dev_type device_type)
{
	struct go_cfg_drvdata *drvdata = hid_get_drvdata(to_hid_device(dev));
	ssize_t count = 0;
	int ret;
	u8 i;

	ret = mcu_property_out(drvdata->hdev, MCU_CONFIG_DATA,
			       GET_FEATURE_STATUS, index, device_type, NULL, 0);
	if (ret)
		return ret;

	switch (index) {
	case FEATURE_IMU_ENABLE:
		switch (device_type) {
		case LEFT_CONTROLLER:
			i = drvdata->imu_left_sensor_en;
			break;
		case RIGHT_CONTROLLER:
			i = drvdata->imu_right_sensor_en;
			break;
		default:
			return -EINVAL;
		}
		if (i >= ARRAY_SIZE(enabled_status_text))
			return -EINVAL;

		count = sysfs_emit(buf, "%s\n", enabled_status_text[i]);
		break;
	case FEATURE_IMU_BYPASS:
		switch (device_type) {
		case LEFT_CONTROLLER:
			i = drvdata->imu_left_bypass_en;
			break;
		case RIGHT_CONTROLLER:
			i = drvdata->imu_right_bypass_en;
			break;
		default:
			return -EINVAL;
		}
		if (i >= ARRAY_SIZE(enabled_status_text))
			return -EINVAL;

		count = sysfs_emit(buf, "%s\n", enabled_status_text[i]);
		break;
	case FEATURE_LIGHT_ENABLE:
		i = drvdata->rgb_en;
		if (i >= ARRAY_SIZE(enabled_status_text))
			return -EINVAL;

		count = sysfs_emit(buf, "%s\n", enabled_status_text[i]);
		break;
	case FEATURE_TOUCHPAD_ENABLE:
		i = drvdata->tp_en;
		if (i >= ARRAY_SIZE(enabled_status_text))
			return -EINVAL;

		count = sysfs_emit(buf, "%s\n", enabled_status_text[i]);
		break;
	case FEATURE_AUTO_SLEEP_TIME:
		switch (device_type) {
		case LEFT_CONTROLLER:
			i = drvdata->gp_left_auto_sleep_time;
			break;
		case RIGHT_CONTROLLER:
			i = drvdata->gp_right_auto_sleep_time;
			break;
		default:
			return -EINVAL;
		}
		count = sysfs_emit(buf, "%u\n", i);
		break;
	case FEATURE_FPS_SWITCH_STATUS:
		i = drvdata->fps_mode;
		if (i >= ARRAY_SIZE(fps_switch_text))
			return -EINVAL;

		count = sysfs_emit(buf, "%s\n", fps_switch_text[i]);
		break;
	case FEATURE_GAMEPAD_MODE:
		i = drvdata->gp_mode;
		if (i >= ARRAY_SIZE(gamepad_mode_text))
			return -EINVAL;

		count = sysfs_emit(buf, "%s\n", gamepad_mode_text[i]);
		break;
	default:
		return -EINVAL;
	}

	return count;
}

static ssize_t feature_status_options(struct device *dev,
				      struct device_attribute *attr, char *buf,
				      enum feature_status_index index)
{
	ssize_t count = 0;
	unsigned int i;

	switch (index) {
	case FEATURE_IMU_ENABLE:
	case FEATURE_IMU_BYPASS:
	case FEATURE_LIGHT_ENABLE:
	case FEATURE_TOUCHPAD_ENABLE:
		for (i = 1; i < ARRAY_SIZE(enabled_status_text); i++) {
			count += sysfs_emit_at(buf, count, "%s ",
					       enabled_status_text[i]);
		}
		break;
	case FEATURE_AUTO_SLEEP_TIME:
		return sysfs_emit(buf, "0-255\n");
	case FEATURE_FPS_SWITCH_STATUS:
		for (i = 1; i < ARRAY_SIZE(fps_switch_text); i++) {
			count += sysfs_emit_at(buf, count, "%s ",
					       fps_switch_text[i]);
		}
		break;
	case FEATURE_GAMEPAD_MODE:
		for (i = 1; i < ARRAY_SIZE(gamepad_mode_text); i++) {
			count += sysfs_emit_at(buf, count, "%s ",
					       gamepad_mode_text[i]);
		}
		break;
	default:
		return -EINVAL;
	}

	if (count)
		buf[count - 1] = '\n';

	return count;
}

static ssize_t motor_config_store(struct device *dev,
				  struct device_attribute *attr,
				  const char *buf, size_t count,
				  enum motor_cfg_index index,
				  enum dev_type device_type)
{
	struct go_cfg_drvdata *drvdata = hid_get_drvdata(to_hid_device(dev));
	size_t size = 1;
	u8 val = 0;
	int ret;

	switch (index) {
	case MOTOR_CFG_ALL:
		return -EINVAL;
	case MOTOR_INTENSITY:
		ret = sysfs_match_string(intensity_text, buf);
		val = ret;
		break;
	case VIBRATION_NOTIFY_ENABLE:
		ret = sysfs_match_string(enabled_status_text, buf);
		val = ret;
		break;
	case RUMBLE_MODE:
		ret = sysfs_match_string(rumble_mode_text, buf);
		val = ret;
		break;
	case TP_VIBRATION_ENABLE:
		ret = sysfs_match_string(enabled_status_text, buf);
		val = ret;
		break;
	case TP_VIBRATION_INTENSITY:
		ret = sysfs_match_string(intensity_text, buf);
		val = ret;
		break;
	}

	if (ret < 0)
		return ret;

	if (!val)
		size = 0;

	ret = mcu_property_out(drvdata->hdev, MCU_CONFIG_DATA, SET_MOTOR_CFG,
			       index, device_type, &val, size);
	if (ret < 0)
		return ret;

	return count;
}

static ssize_t motor_config_show(struct device *dev,
				 struct device_attribute *attr, char *buf,
				 enum motor_cfg_index index,
				 enum dev_type device_type)
{
	struct go_cfg_drvdata *drvdata = hid_get_drvdata(to_hid_device(dev));
	ssize_t count = 0;
	int ret;
	u8 i;

	ret = mcu_property_out(drvdata->hdev, MCU_CONFIG_DATA, GET_MOTOR_CFG,
			       index, device_type, NULL, 0);
	if (ret)
		return ret;

	switch (index) {
	case MOTOR_CFG_ALL:
		return -EINVAL;
	case MOTOR_INTENSITY:
		i = drvdata->gp_rumble_intensity;
		if (i >= ARRAY_SIZE(intensity_text))
			return -EINVAL;

		count = sysfs_emit(buf, "%s\n", intensity_text[i]);
		break;
	case VIBRATION_NOTIFY_ENABLE:
		switch (device_type) {
		case LEFT_CONTROLLER:
			i = drvdata->gp_left_notify_en;
			break;
		case RIGHT_CONTROLLER:
			i = drvdata->gp_right_notify_en;
			break;
		default:
			return -EINVAL;
		}
		if (i >= ARRAY_SIZE(enabled_status_text))
			return -EINVAL;

		count = sysfs_emit(buf, "%s\n", enabled_status_text[i]);
		break;
	case RUMBLE_MODE:
		switch (device_type) {
		case LEFT_CONTROLLER:
			i = drvdata->gp_left_rumble_mode;
			break;
		case RIGHT_CONTROLLER:
			i = drvdata->gp_right_rumble_mode;
			break;
		default:
			return -EINVAL;
		}
		if (i >= ARRAY_SIZE(rumble_mode_text))
			return -EINVAL;

		count = sysfs_emit(buf, "%s\n", rumble_mode_text[i]);
		break;
	case TP_VIBRATION_ENABLE:
		i = drvdata->tp_vibration_en;
		if (i >= ARRAY_SIZE(enabled_status_text))
			return -EINVAL;

		count = sysfs_emit(buf, "%s\n", enabled_status_text[i]);
		break;
	case TP_VIBRATION_INTENSITY:
		i = drvdata->tp_vibration_intensity;
		if (i >= ARRAY_SIZE(intensity_text))
			return -EINVAL;

		count = sysfs_emit(buf, "%s\n", intensity_text[i]);
		break;
	}

	return count;
}

static ssize_t motor_config_options(struct device *dev,
				    struct device_attribute *attr, char *buf,
				    enum motor_cfg_index index)
{
	ssize_t count = 0;
	unsigned int i;

	switch (index) {
	case MOTOR_CFG_ALL:
		break;
	case RUMBLE_MODE:
		for (i = 1; i < ARRAY_SIZE(rumble_mode_text); i++) {
			count += sysfs_emit_at(buf, count, "%s ",
					       rumble_mode_text[i]);
		}
		break;
	case MOTOR_INTENSITY:
	case TP_VIBRATION_INTENSITY:
		for (i = 1; i < ARRAY_SIZE(intensity_text); i++) {
			count += sysfs_emit_at(buf, count, "%s ",
					       intensity_text[i]);
		}
		break;
	case VIBRATION_NOTIFY_ENABLE:
	case TP_VIBRATION_ENABLE:
		for (i = 1; i < ARRAY_SIZE(enabled_status_text); i++) {
			count += sysfs_emit_at(buf, count, "%s ",
					       enabled_status_text[i]);
		}
		break;
	}

	if (count)
		buf[count - 1] = '\n';

	return count;
}

static ssize_t fps_mode_dpi_store(struct device *dev,
				  struct device_attribute *attr,
				  const char *buf, size_t count)

{
	struct go_cfg_drvdata *drvdata = hid_get_drvdata(to_hid_device(dev));
	size_t size = 4;
	u32 value;
	u8 val[4];
	int ret;

	ret = kstrtou32(buf, 10, &value);
	if (ret)
		return ret;

	if (value != 500 && value != 800 && value != 1200 && value != 1800)
		return -EINVAL;

	put_unaligned_le32(value, val);

	ret = mcu_property_out(drvdata->hdev, MCU_CONFIG_DATA, SET_DPI_CFG,
			       FPS_MODE_DPI, UNSPECIFIED, val, size);
	if (ret < 0)
		return ret;

	return count;
}

static ssize_t fps_mode_dpi_show(struct device *dev,
				 struct device_attribute *attr, char *buf)
{
	struct go_cfg_drvdata *drvdata = hid_get_drvdata(to_hid_device(dev));
	int ret;

	ret = mcu_property_out(drvdata->hdev, MCU_CONFIG_DATA, GET_DPI_CFG,
			       FPS_MODE_DPI, UNSPECIFIED, NULL, 0);
	if (ret < 0)
		return ret;

	return sysfs_emit(buf, "%u\n", drvdata->mouse_dpi);
}

static ssize_t fps_mode_dpi_index_show(struct device *dev,
				       struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "500 800 1200 1800\n");
}

static u8 *go_cal_status_ptr(struct go_cfg_drvdata *drvdata, enum dev_type device_type,
			     enum cal_device_type cal_type)
{
	switch (device_type) {
	case LEFT_CONTROLLER:
		switch (cal_type) {
		case CALDEV_GYROSCOPE:
			return &drvdata->gp_left_gyro_cal_status;
		case CALDEV_JOYSTICK:
			return &drvdata->gp_left_joy_cal_status;
		case CALDEV_TRIGGER:
			return &drvdata->gp_left_trigg_cal_status;
		default:
			return NULL;
		}
	case RIGHT_CONTROLLER:
		switch (cal_type) {
		case CALDEV_GYROSCOPE:
			return &drvdata->gp_right_gyro_cal_status;
		case CALDEV_JOYSTICK:
			return &drvdata->gp_right_joy_cal_status;
		case CALDEV_TRIGGER:
			return &drvdata->gp_right_trigg_cal_status;
		default:
			return NULL;
		}
	default:
		return NULL;
	}
}

static ssize_t device_status_show(struct device *dev,
				  struct device_attribute *attr, char *buf,
				  enum device_status_index index,
				  enum dev_type device_type,
				  enum cal_device_type cal_type)
{
	struct go_cfg_drvdata *drvdata = hid_get_drvdata(to_hid_device(dev));
	u8 i;

	switch (index) {
	case GET_CAL_STATUS:
		switch (device_type) {
		case LEFT_CONTROLLER:
			switch (cal_type) {
			case CALDEV_GYROSCOPE:
				i = drvdata->gp_left_gyro_cal_status;
				break;
			case CALDEV_JOYSTICK:
				i = drvdata->gp_left_joy_cal_status;
				break;
			case CALDEV_TRIGGER:
				i = drvdata->gp_left_trigg_cal_status;
				break;
			default:
				return -EINVAL;
			}
			break;
		case RIGHT_CONTROLLER:
			switch (cal_type) {
			case CALDEV_GYROSCOPE:
				i = drvdata->gp_right_gyro_cal_status;
				break;
			case CALDEV_JOYSTICK:
				i = drvdata->gp_right_joy_cal_status;
				break;
			case CALDEV_TRIGGER:
				i = drvdata->gp_right_trigg_cal_status;
				break;
			default:
				return -EINVAL;
			}
			break;
		default:
			return -EINVAL;
		}
		break;
	default:
		return -EINVAL;
	}

	if (i >= ARRAY_SIZE(cal_status_text))
		return -EINVAL;

	return sysfs_emit(buf, "%s\n", cal_status_text[i]);
}

static ssize_t calibrate_config_store(struct device *dev,
				      struct device_attribute *attr,
				      const char *buf, u8 cmd, u8 sub_cmd,
				      size_t count, enum dev_type device_type,
				      u8 cal_type)
{
	struct go_cfg_drvdata *drvdata = hid_get_drvdata(to_hid_device(dev));
	u8 val;
	int ret;

	ret = sysfs_match_string(cal_enabled_text, buf);
	if (ret < 0)
		return ret;
	if (ret == CAL_UNKNOWN)
		return -EINVAL;

	val = ret;
	if (val == CAL_START) {
		u8 *cal_status = go_cal_status_ptr(drvdata, device_type, cal_type);

		if (!cal_status)
			return -EINVAL;

		*cal_status = CAL_STAT_UNKNOWN;
	}

	ret = mcu_property_out(drvdata->hdev, MCU_CONFIG_DATA, cmd, sub_cmd,
			       device_type, &val, sizeof(val));
	if (ret < 0)
		return ret;

	return count;
}

static ssize_t calibrate_config_options(struct device *dev,
					struct device_attribute *attr,
					char *buf)
{
	ssize_t count = 0;
	unsigned int i;

	for (i = 1; i < ARRAY_SIZE(cal_enabled_text); i++)
		count += sysfs_emit_at(buf, count, "%s ", cal_enabled_text[i]);

	buf[count - 1] = '\n';

	return count;
}

static ssize_t os_mode_store(struct device *dev, struct device_attribute *attr,
			     const char *buf, size_t count)
{
	struct go_cfg_drvdata *drvdata = hid_get_drvdata(to_hid_device(dev));
	size_t size = 1;
	int ret;
	u8 val;

	ret = sysfs_match_string(os_mode_text, buf);
	if (ret <= 0)
		return ret;

	val = ret;
	ret = mcu_property_out(drvdata->hdev, OS_MODE_DATA, FEATURE_OS_MODE,
			       SET_OS_MODE, USB_MCU, &val, size);
	if (ret < 0)
		return ret;

	drvdata->os_mode = val;

	return count;
}

static ssize_t os_mode_show(struct device *dev, struct device_attribute *attr,
			    char *buf)
{
	struct go_cfg_drvdata *drvdata = hid_get_drvdata(to_hid_device(dev));
	ssize_t count = 0;
	int ret;
	u8 i;

	ret = mcu_property_out(drvdata->hdev, OS_MODE_DATA, FEATURE_OS_MODE,
			       GET_OS_MODE, USB_MCU, NULL, 0);
	if (ret)
		return ret;

	i = drvdata->os_mode;
	if (i >= ARRAY_SIZE(os_mode_text))
		return -EINVAL;

	count = sysfs_emit(buf, "%s\n", os_mode_text[i]);

	return count;
}

static ssize_t os_mode_index_show(struct device *dev,
				  struct device_attribute *attr, char *buf)
{
	ssize_t count = 0;
	unsigned int i;

	for (i = 1; i < ARRAY_SIZE(os_mode_text); i++)
		count += sysfs_emit_at(buf, count, "%s ", os_mode_text[i]);

	if (count)
		buf[count - 1] = '\n';

	return count;
}

static int rgb_cfg_call(struct hid_device *hdev, enum mcu_command_index cmd,
			enum rgb_config_index index, u8 *val, size_t size)
{
	if (cmd != SET_RGB_CFG && cmd != GET_RGB_CFG)
		return -EINVAL;

	if (index < LIGHT_CFG_ALL || index > USR_LIGHT_PROFILE_3)
		return -EINVAL;

	return mcu_property_out(hdev, MCU_CONFIG_DATA, cmd, index, UNSPECIFIED,
				val, size);
}

static int rgb_attr_show(struct go_cfg_drvdata *drvdata)
{
	enum rgb_config_index index;

	index = drvdata->rgb_profile + 3;

	return rgb_cfg_call(drvdata->hdev, GET_RGB_CFG, index, NULL, 0);
}

static ssize_t rgb_effect_store(struct device *dev,
				struct device_attribute *attr, const char *buf,
				size_t count)
{
	struct led_classdev *led_cdev = dev_get_drvdata(dev);
	struct led_classdev_mc *mc_cdev = lcdev_to_mccdev(led_cdev);
	struct go_cfg_drvdata *drvdata = container_of(mc_cdev,
					     struct go_cfg_drvdata, led_mc);
	enum rgb_config_index index;
	u8 effect;
	int ret;

	ret = sysfs_match_string(rgb_effect_text, buf);
	if (ret < 0)
		return ret;

	effect = ret;
	index = drvdata->rgb_profile + 3;
	u8 rgb_profile[6] = { effect,
			      mc_cdev->subled_info[0].intensity,
			      mc_cdev->subled_info[1].intensity,
			      mc_cdev->subled_info[2].intensity,
			      drvdata->led_mc.led_cdev.brightness,
			      drvdata->rgb_speed };

	ret = rgb_cfg_call(drvdata->hdev, SET_RGB_CFG, index, rgb_profile, 6);
	if (ret)
		return ret;

	drvdata->rgb_effect = effect;
	return count;
}

static ssize_t rgb_effect_show(struct device *dev,
			       struct device_attribute *attr, char *buf)
{
	struct led_classdev *led_cdev = dev_get_drvdata(dev);
	struct led_classdev_mc *mc_cdev = lcdev_to_mccdev(led_cdev);
	struct go_cfg_drvdata *drvdata = container_of(mc_cdev,
					     struct go_cfg_drvdata, led_mc);
	int ret;

	ret = rgb_attr_show(drvdata);
	if (ret)
		return ret;

	if (drvdata->rgb_effect >= ARRAY_SIZE(rgb_effect_text))
		return -EINVAL;

	return sysfs_emit(buf, "%s\n", rgb_effect_text[drvdata->rgb_effect]);
}

static ssize_t rgb_effect_index_show(struct device *dev,
				     struct device_attribute *attr, char *buf)
{
	ssize_t count = 0;
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(rgb_effect_text); i++)
		count += sysfs_emit_at(buf, count, "%s ", rgb_effect_text[i]);

	if (count)
		buf[count - 1] = '\n';

	return count;
}

static ssize_t rgb_speed_store(struct device *dev,
			       struct device_attribute *attr, const char *buf,
			       size_t count)
{
	struct led_classdev *led_cdev = dev_get_drvdata(dev);
	struct led_classdev_mc *mc_cdev = lcdev_to_mccdev(led_cdev);
	struct go_cfg_drvdata *drvdata = container_of(mc_cdev,
					     struct go_cfg_drvdata, led_mc);
	enum rgb_config_index index;
	int val = 0;
	int ret;

	ret = kstrtoint(buf, 10, &val);
	if (ret)
		return ret;

	if (val < 0 || val > 100)
		return -EINVAL;

	/* This is a delay setting, invert logic for consistency with other drivers */
	val = 100 - val;

	index = drvdata->rgb_profile + 3;
	u8 rgb_profile[6] = { drvdata->rgb_effect,
			      mc_cdev->subled_info[0].intensity,
			      mc_cdev->subled_info[1].intensity,
			      mc_cdev->subled_info[2].intensity,
			      drvdata->led_mc.led_cdev.brightness,
			      val };

	ret = rgb_cfg_call(drvdata->hdev, SET_RGB_CFG, index, rgb_profile, 6);
	if (ret)
		return ret;

	drvdata->rgb_speed = val;

	return count;
}

static ssize_t rgb_speed_show(struct device *dev, struct device_attribute *attr,
			      char *buf)
{
	struct led_classdev *led_cdev = dev_get_drvdata(dev);
	struct led_classdev_mc *mc_cdev = lcdev_to_mccdev(led_cdev);
	struct go_cfg_drvdata *drvdata = container_of(mc_cdev,
					     struct go_cfg_drvdata, led_mc);
	int ret, val;

	ret = rgb_attr_show(drvdata);
	if (ret)
		return ret;

	if (drvdata->rgb_speed > 100)
		return -EINVAL;

	val = drvdata->rgb_speed;

	return sysfs_emit(buf, "%hhu\n", val);
}

static ssize_t rgb_speed_range_show(struct device *dev,
				    struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "0-100\n");
}

static ssize_t rgb_mode_store(struct device *dev, struct device_attribute *attr,
			      const char *buf, size_t count)
{
	struct led_classdev *led_cdev = dev_get_drvdata(dev);
	struct led_classdev_mc *mc_cdev = lcdev_to_mccdev(led_cdev);
	struct go_cfg_drvdata *drvdata = container_of(mc_cdev,
					     struct go_cfg_drvdata, led_mc);
	int ret;
	u8 val;

	ret = sysfs_match_string(rgb_mode_text, buf);
	if (ret <= 0)
		return ret;

	val = ret;

	ret = rgb_cfg_call(drvdata->hdev, SET_RGB_CFG, LIGHT_MODE_SEL, &val, 1);
	if (ret)
		return ret;

	drvdata->rgb_mode = val;

	return count;
}

static ssize_t rgb_mode_show(struct device *dev, struct device_attribute *attr,
			     char *buf)
{
	struct led_classdev *led_cdev = dev_get_drvdata(dev);
	struct led_classdev_mc *mc_cdev = lcdev_to_mccdev(led_cdev);
	struct go_cfg_drvdata *drvdata = container_of(mc_cdev,
					     struct go_cfg_drvdata, led_mc);
	int ret;

	ret = rgb_cfg_call(drvdata->hdev, GET_RGB_CFG, LIGHT_MODE_SEL, NULL, 0);
	if (ret)
		return ret;

	if (drvdata->rgb_mode >= ARRAY_SIZE(rgb_mode_text))
		return -EINVAL;

	return sysfs_emit(buf, "%s\n", rgb_mode_text[drvdata->rgb_mode]);
}

static ssize_t rgb_mode_index_show(struct device *dev,
				   struct device_attribute *attr, char *buf)
{
	ssize_t count = 0;
	unsigned int i;

	for (i = 1; i < ARRAY_SIZE(rgb_mode_text); i++)
		count += sysfs_emit_at(buf, count, "%s ", rgb_mode_text[i]);

	if (count)
		buf[count - 1] = '\n';

	return count;
}

static ssize_t rgb_profile_store(struct device *dev,
				 struct device_attribute *attr, const char *buf,
				 size_t count)
{
	struct led_classdev *led_cdev = dev_get_drvdata(dev);
	struct led_classdev_mc *mc_cdev = lcdev_to_mccdev(led_cdev);
	struct go_cfg_drvdata *drvdata = container_of(mc_cdev,
					     struct go_cfg_drvdata, led_mc);
	size_t size = 1;
	int ret;
	u8 val;

	ret = kstrtou8(buf, 10, &val);
	if (ret < 0)
		return ret;

	if (val < 1 || val > 3)
		return -EINVAL;

	ret = rgb_cfg_call(drvdata->hdev, SET_RGB_CFG, LIGHT_PROFILE_SEL, &val, size);
	if (ret)
		return ret;

	drvdata->rgb_profile = val;

	return count;
}

static ssize_t rgb_profile_show(struct device *dev,
				struct device_attribute *attr, char *buf)
{
	struct led_classdev *led_cdev = dev_get_drvdata(dev);
	struct led_classdev_mc *mc_cdev = lcdev_to_mccdev(led_cdev);
	struct go_cfg_drvdata *drvdata = container_of(mc_cdev,
					     struct go_cfg_drvdata, led_mc);
	int ret;

	ret = rgb_cfg_call(drvdata->hdev, GET_RGB_CFG, LIGHT_PROFILE_SEL, NULL, 0);
	if (ret)
		return ret;

	if (drvdata->rgb_profile < 1 || drvdata->rgb_profile > 3)
		return -EINVAL;

	return sysfs_emit(buf, "%hhu\n", drvdata->rgb_profile);
}

static ssize_t rgb_profile_range_show(struct device *dev,
				      struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "1-3\n");
}

static void hid_go_brightness_set(struct led_classdev *led_cdev,
				  enum led_brightness brightness)
{
	struct led_classdev_mc *mc_cdev = lcdev_to_mccdev(led_cdev);
	struct go_cfg_drvdata *drvdata = container_of(mc_cdev,
						      struct go_cfg_drvdata, led_mc);
	enum rgb_config_index index;
	int ret;

	if (drvdata->legacy) {
		ret = legacy_rgb_set_profile(drvdata, drvdata->rgb_effect,
					     brightness);
		if (ret) {
			dev_err(led_cdev->dev,
				"Failed to write legacy RGB profile: %i\n", ret);
			return;
		}

		led_cdev->brightness = brightness;
		return;
	}

	if (brightness > led_cdev->max_brightness) {
		dev_err(led_cdev->dev, "Invalid argument\n");
		return;
	}

	index = drvdata->rgb_profile + 3;
	u8 rgb_profile[6] = { drvdata->rgb_effect,
			      mc_cdev->subled_info[0].intensity,
			      mc_cdev->subled_info[1].intensity,
			      mc_cdev->subled_info[2].intensity,
			      brightness,
			      drvdata->rgb_speed };

	ret = rgb_cfg_call(drvdata->hdev, SET_RGB_CFG, index, rgb_profile, 6);
	switch (ret) {
	case 0:
		led_cdev->brightness = brightness;
		break;
	case -ENODEV: /* during switch to IAP -ENODEV is expected */
	case -ENOSYS: /* during rmmod -ENOSYS is expected */
		dev_dbg(led_cdev->dev, "Failed to write RGB profile: %i\n", ret);
		break;
	default:
		dev_err(led_cdev->dev, "Failed to write RGB profile: %i\n", ret);
	}
}

#define LEGO_DEVICE_ATTR_RW(_name, _attrname, _dtype, _rtype, _group)         \
	static ssize_t _name##_store(struct device *dev,                      \
				     struct device_attribute *attr,           \
				     const char *buf, size_t count)           \
	{                                                                     \
		return _group##_store(dev, attr, buf, count, _name.index,     \
				      _dtype);                                \
	}                                                                     \
	static ssize_t _name##_show(struct device *dev,                       \
				    struct device_attribute *attr, char *buf) \
	{                                                                     \
		return _group##_show(dev, attr, buf, _name.index, _dtype);    \
	}                                                                     \
	static ssize_t _name##_##_rtype##_show(                               \
		struct device *dev, struct device_attribute *attr, char *buf) \
	{                                                                     \
		return _group##_options(dev, attr, buf, _name.index);         \
	}                                                                     \
	static DEVICE_ATTR_RW_NAMED(_name, _attrname)

#define LEGO_DEVICE_ATTR_WO(_name, _attrname, _dtype, _group)             \
	static ssize_t _name##_store(struct device *dev,                  \
				     struct device_attribute *attr,       \
				     const char *buf, size_t count)       \
	{                                                                 \
		return _group##_store(dev, attr, buf, count, _name.index, \
				      _dtype);                            \
	}                                                                 \
	static DEVICE_ATTR_WO_NAMED(_name, _attrname)

#define LEGO_DEVICE_ATTR_RO(_name, _attrname, _dtype, _group)                 \
	static ssize_t _name##_show(struct device *dev,                       \
				    struct device_attribute *attr, char *buf) \
	{                                                                     \
		return _group##_show(dev, attr, buf, _name.index, _dtype);    \
	}                                                                     \
	static DEVICE_ATTR_RO_NAMED(_name, _attrname)

#define LEGO_CAL_DEVICE_ATTR(_name, _attrname, _scmd, _dtype, _rtype)         \
	static ssize_t _name##_store(struct device *dev,                      \
				     struct device_attribute *attr,           \
				     const char *buf, size_t count)           \
	{                                                                     \
		return calibrate_config_store(dev, attr, buf, _name.index,    \
					      _scmd, count, _dtype,           \
					      _name.cal_type);                   \
	}                                                                     \
	static ssize_t _name##_##_rtype##_show(                               \
		struct device *dev, struct device_attribute *attr, char *buf) \
	{                                                                     \
		return calibrate_config_options(dev, attr, buf);              \
	}                                                                     \
	static DEVICE_ATTR_WO_NAMED(_name, _attrname)

#define LEGO_DEVICE_STATUS_ATTR(_name, _attrname, _scmd, _dtype)              \
	static ssize_t _name##_show(struct device *dev,                       \
				    struct device_attribute *attr, char *buf) \
	{                                                                     \
		return device_status_show(dev, attr, buf, _name.index, _scmd, \
					  _dtype);                            \
	}                                                                     \
	static DEVICE_ATTR_RO_NAMED(_name, _attrname)

/* Gamepad - MCU */
static struct go_cfg_attr version_product_mcu = { PRODUCT_VERSION };
LEGO_DEVICE_ATTR_RO(version_product_mcu, "product_version", USB_MCU, version);

static struct go_cfg_attr version_protocol_mcu = { PROTOCOL_VERSION };
LEGO_DEVICE_ATTR_RO(version_protocol_mcu, "protocol_version", USB_MCU, version);

static struct go_cfg_attr version_firmware_mcu = { FIRMWARE_VERSION };
LEGO_DEVICE_ATTR_RO(version_firmware_mcu, "firmware_version", USB_MCU, version);

static struct go_cfg_attr version_hardware_mcu = { HARDWARE_VERSION };
LEGO_DEVICE_ATTR_RO(version_hardware_mcu, "hardware_version", USB_MCU, version);

static struct go_cfg_attr version_gen_mcu = { HARDWARE_GENERATION };
LEGO_DEVICE_ATTR_RO(version_gen_mcu, "hardware_generation", USB_MCU, version);

static struct go_cfg_attr fps_switch_status = { FEATURE_FPS_SWITCH_STATUS };
LEGO_DEVICE_ATTR_RO(fps_switch_status, "fps_switch_status", UNSPECIFIED,
		    feature_status);

static struct go_cfg_attr gamepad_mode = { FEATURE_GAMEPAD_MODE };
LEGO_DEVICE_ATTR_RW(gamepad_mode, "mode", UNSPECIFIED, index, feature_status);
static DEVICE_ATTR_RO_NAMED(gamepad_mode_index, "mode_index");

static struct go_cfg_attr reset_mcu = { FEATURE_RESET_GAMEPAD };
LEGO_DEVICE_ATTR_WO(reset_mcu, "reset_mcu", USB_MCU, feature_status);

static struct go_cfg_attr gamepad_rumble_intensity = { MOTOR_INTENSITY };
LEGO_DEVICE_ATTR_RW(gamepad_rumble_intensity, "rumble_intensity", UNSPECIFIED,
		    index, motor_config);
static DEVICE_ATTR_RO_NAMED(gamepad_rumble_intensity_index,
			    "rumble_intensity_index");

static DEVICE_ATTR_RW(fps_mode_dpi);
static DEVICE_ATTR_RO(fps_mode_dpi_index);

static DEVICE_ATTR_RW(os_mode);
static DEVICE_ATTR_RO(os_mode_index);

static struct attribute *mcu_attrs[] = {
	&dev_attr_fps_mode_dpi.attr,
	&dev_attr_fps_mode_dpi_index.attr,
	&dev_attr_fps_switch_status.attr,
	&dev_attr_gamepad_mode.attr,
	&dev_attr_gamepad_mode_index.attr,
	&dev_attr_gamepad_rumble_intensity.attr,
	&dev_attr_gamepad_rumble_intensity_index.attr,
	&dev_attr_os_mode.attr,
	&dev_attr_os_mode_index.attr,
	&dev_attr_reset_mcu.attr,
	&dev_attr_version_firmware_mcu.attr,
	&dev_attr_version_gen_mcu.attr,
	&dev_attr_version_hardware_mcu.attr,
	&dev_attr_version_product_mcu.attr,
	&dev_attr_version_protocol_mcu.attr,
	NULL,
};

static const struct attribute_group mcu_attr_group = {
	.attrs = mcu_attrs,
};

/* Gamepad - TX Dongle */
static struct go_cfg_attr version_product_tx_dongle = { PRODUCT_VERSION };
LEGO_DEVICE_ATTR_RO(version_product_tx_dongle, "product_version", TX_DONGLE, version);

static struct go_cfg_attr version_protocol_tx_dongle = { PROTOCOL_VERSION };
LEGO_DEVICE_ATTR_RO(version_protocol_tx_dongle, "protocol_version", TX_DONGLE, version);

static struct go_cfg_attr version_firmware_tx_dongle = { FIRMWARE_VERSION };
LEGO_DEVICE_ATTR_RO(version_firmware_tx_dongle, "firmware_version", TX_DONGLE, version);

static struct go_cfg_attr version_hardware_tx_dongle = { HARDWARE_VERSION };
LEGO_DEVICE_ATTR_RO(version_hardware_tx_dongle, "hardware_version", TX_DONGLE, version);

static struct go_cfg_attr version_gen_tx_dongle = { HARDWARE_GENERATION };
LEGO_DEVICE_ATTR_RO(version_gen_tx_dongle, "hardware_generation", TX_DONGLE, version);

static struct go_cfg_attr reset_tx_dongle = { FEATURE_RESET_GAMEPAD };
LEGO_DEVICE_ATTR_RO(reset_tx_dongle, "reset", TX_DONGLE, feature_status);

static struct attribute *tx_dongle_attrs[] = {
	&dev_attr_reset_tx_dongle.attr,
	&dev_attr_version_hardware_tx_dongle.attr,
	&dev_attr_version_firmware_tx_dongle.attr,
	&dev_attr_version_gen_tx_dongle.attr,
	&dev_attr_version_product_tx_dongle.attr,
	&dev_attr_version_protocol_tx_dongle.attr,
	NULL,
};

static const struct attribute_group tx_dongle_attr_group = {
	.name = "tx_dongle",
	.attrs = tx_dongle_attrs,
};

/* Gamepad - Left */
static struct go_cfg_attr version_product_left = { PRODUCT_VERSION };
LEGO_DEVICE_ATTR_RO(version_product_left, "product_version", LEFT_CONTROLLER, version);

static struct go_cfg_attr version_protocol_left = { PROTOCOL_VERSION };
LEGO_DEVICE_ATTR_RO(version_protocol_left, "protocol_version", LEFT_CONTROLLER, version);

static struct go_cfg_attr version_firmware_left = { FIRMWARE_VERSION };
LEGO_DEVICE_ATTR_RO(version_firmware_left, "firmware_version", LEFT_CONTROLLER, version);

static struct go_cfg_attr version_hardware_left = { HARDWARE_VERSION };
LEGO_DEVICE_ATTR_RO(version_hardware_left, "hardware_version", LEFT_CONTROLLER, version);

static struct go_cfg_attr version_gen_left = { HARDWARE_GENERATION };
LEGO_DEVICE_ATTR_RO(version_gen_left, "hardware_generation", LEFT_CONTROLLER, version);

static struct go_cfg_attr auto_sleep_time_left = { FEATURE_AUTO_SLEEP_TIME };
LEGO_DEVICE_ATTR_RW(auto_sleep_time_left, "auto_sleep_time", LEFT_CONTROLLER,
		    range, feature_status);
static DEVICE_ATTR_RO_NAMED(auto_sleep_time_left_range,
			    "auto_sleep_time_range");

static struct go_cfg_attr imu_bypass_left = { FEATURE_IMU_BYPASS };
LEGO_DEVICE_ATTR_RW(imu_bypass_left, "imu_bypass_enabled", LEFT_CONTROLLER,
		    index, feature_status);
static DEVICE_ATTR_RO_NAMED(imu_bypass_left_index, "imu_bypass_enabled_index");

static struct go_cfg_attr imu_enabled_left = { FEATURE_IMU_ENABLE };
LEGO_DEVICE_ATTR_RW(imu_enabled_left, "imu_enabled", LEFT_CONTROLLER, index,
		    feature_status);
static DEVICE_ATTR_RO_NAMED(imu_enabled_left_index, "imu_enabled_index");

static struct go_cfg_attr reset_left = { FEATURE_RESET_GAMEPAD };
LEGO_DEVICE_ATTR_WO(reset_left, "reset", LEFT_CONTROLLER, feature_status);

static struct go_cfg_attr rumble_mode_left = { RUMBLE_MODE };
LEGO_DEVICE_ATTR_RW(rumble_mode_left, "rumble_mode", LEFT_CONTROLLER, index,
		    motor_config);
static DEVICE_ATTR_RO_NAMED(rumble_mode_left_index, "rumble_mode_index");

static struct go_cfg_attr rumble_notification_left = { VIBRATION_NOTIFY_ENABLE };
LEGO_DEVICE_ATTR_RW(rumble_notification_left, "rumble_notification",
		    LEFT_CONTROLLER, index, motor_config);
static DEVICE_ATTR_RO_NAMED(rumble_notification_left_index,
			    "rumble_notification_index");

static struct go_cal_cfg_attr cal_trigg_left = {
	SET_TRIGGER_CFG, CALDEV_TRIGGER
};
LEGO_CAL_DEVICE_ATTR(cal_trigg_left, "calibrate_trigger", TRIGGER_CALIBRATE,
		     LEFT_CONTROLLER, index);
static DEVICE_ATTR_RO_NAMED(cal_trigg_left_index, "calibrate_trigger_index");

static struct go_cal_cfg_attr cal_joy_left = {
	SET_JOYSTICK_CFG, CALDEV_JOYSTICK
};
LEGO_CAL_DEVICE_ATTR(cal_joy_left, "calibrate_joystick", JOYSTICK_CALIBRATE,
		     LEFT_CONTROLLER, index);
static DEVICE_ATTR_RO_NAMED(cal_joy_left_index, "calibrate_joystick_index");

static struct go_cal_cfg_attr cal_gyro_left = {
	SET_GYRO_CFG, CALDEV_GYROSCOPE
};
LEGO_CAL_DEVICE_ATTR(cal_gyro_left, "calibrate_gyro", GYRO_CALIBRATE,
		     LEFT_CONTROLLER, index);
static DEVICE_ATTR_RO_NAMED(cal_gyro_left_index, "calibrate_gyro_index");

static struct go_cfg_attr cal_trigg_left_status = { GET_CAL_STATUS };
LEGO_DEVICE_STATUS_ATTR(cal_trigg_left_status, "calibrate_trigger_status",
			LEFT_CONTROLLER, CALDEV_TRIGGER);

static struct go_cfg_attr cal_joy_left_status = { GET_CAL_STATUS };
LEGO_DEVICE_STATUS_ATTR(cal_joy_left_status, "calibrate_joystick_status",
			LEFT_CONTROLLER, CALDEV_JOYSTICK);

static struct go_cfg_attr cal_gyro_left_status = { GET_CAL_STATUS };
LEGO_DEVICE_STATUS_ATTR(cal_gyro_left_status, "calibrate_gyro_status",
			LEFT_CONTROLLER, CALDEV_GYROSCOPE);

static struct attribute *left_gamepad_attrs[] = {
	&dev_attr_auto_sleep_time_left.attr,
	&dev_attr_auto_sleep_time_left_range.attr,
	&dev_attr_cal_gyro_left.attr,
	&dev_attr_cal_gyro_left_index.attr,
	&dev_attr_cal_gyro_left_status.attr,
	&dev_attr_cal_joy_left.attr,
	&dev_attr_cal_joy_left_index.attr,
	&dev_attr_cal_joy_left_status.attr,
	&dev_attr_cal_trigg_left.attr,
	&dev_attr_cal_trigg_left_index.attr,
	&dev_attr_cal_trigg_left_status.attr,
	&dev_attr_imu_bypass_left.attr,
	&dev_attr_imu_bypass_left_index.attr,
	&dev_attr_imu_enabled_left.attr,
	&dev_attr_imu_enabled_left_index.attr,
	&dev_attr_reset_left.attr,
	&dev_attr_rumble_mode_left.attr,
	&dev_attr_rumble_mode_left_index.attr,
	&dev_attr_rumble_notification_left.attr,
	&dev_attr_rumble_notification_left_index.attr,
	&dev_attr_version_hardware_left.attr,
	&dev_attr_version_firmware_left.attr,
	&dev_attr_version_gen_left.attr,
	&dev_attr_version_product_left.attr,
	&dev_attr_version_protocol_left.attr,
	NULL,
};

static const struct attribute_group left_gamepad_attr_group = {
	.name = "left_handle",
	.attrs = left_gamepad_attrs,
};

/* Gamepad - Right */
static struct go_cfg_attr version_product_right = { PRODUCT_VERSION };
LEGO_DEVICE_ATTR_RO(version_product_right, "product_version", RIGHT_CONTROLLER, version);

static struct go_cfg_attr version_protocol_right = { PROTOCOL_VERSION };
LEGO_DEVICE_ATTR_RO(version_protocol_right, "protocol_version", RIGHT_CONTROLLER, version);

static struct go_cfg_attr version_firmware_right = { FIRMWARE_VERSION };
LEGO_DEVICE_ATTR_RO(version_firmware_right, "firmware_version", RIGHT_CONTROLLER, version);

static struct go_cfg_attr version_hardware_right = { HARDWARE_VERSION };
LEGO_DEVICE_ATTR_RO(version_hardware_right, "hardware_version", RIGHT_CONTROLLER, version);

static struct go_cfg_attr version_gen_right = { HARDWARE_GENERATION };
LEGO_DEVICE_ATTR_RO(version_gen_right, "hardware_generation", RIGHT_CONTROLLER, version);

static struct go_cfg_attr auto_sleep_time_right = { FEATURE_AUTO_SLEEP_TIME };
LEGO_DEVICE_ATTR_RW(auto_sleep_time_right, "auto_sleep_time", RIGHT_CONTROLLER,
		    range, feature_status);
static DEVICE_ATTR_RO_NAMED(auto_sleep_time_right_range,
			    "auto_sleep_time_range");

static struct go_cfg_attr imu_bypass_right = { FEATURE_IMU_BYPASS };
LEGO_DEVICE_ATTR_RW(imu_bypass_right, "imu_bypass_enabled", RIGHT_CONTROLLER,
		    index, feature_status);
static DEVICE_ATTR_RO_NAMED(imu_bypass_right_index, "imu_bypass_enabled_index");

static struct go_cfg_attr imu_enabled_right = { FEATURE_IMU_ENABLE };
LEGO_DEVICE_ATTR_RW(imu_enabled_right, "imu_enabled", RIGHT_CONTROLLER, index,
		    feature_status);
static DEVICE_ATTR_RO_NAMED(imu_enabled_right_index, "imu_enabled_index");

static struct go_cfg_attr reset_right = { FEATURE_RESET_GAMEPAD };
LEGO_DEVICE_ATTR_WO(reset_right, "reset", RIGHT_CONTROLLER, feature_status);

static struct go_cfg_attr rumble_mode_right = { RUMBLE_MODE };
LEGO_DEVICE_ATTR_RW(rumble_mode_right, "rumble_mode", RIGHT_CONTROLLER, index,
		    motor_config);
static DEVICE_ATTR_RO_NAMED(rumble_mode_right_index, "rumble_mode_index");

static struct go_cfg_attr rumble_notification_right = { VIBRATION_NOTIFY_ENABLE };
LEGO_DEVICE_ATTR_RW(rumble_notification_right, "rumble_notification",
		    RIGHT_CONTROLLER, index, motor_config);
static DEVICE_ATTR_RO_NAMED(rumble_notification_right_index,
			    "rumble_notification_index");

static struct go_cal_cfg_attr cal_trigg_right = {
	SET_TRIGGER_CFG, CALDEV_TRIGGER
};
LEGO_CAL_DEVICE_ATTR(cal_trigg_right, "calibrate_trigger", TRIGGER_CALIBRATE,
		     RIGHT_CONTROLLER, index);
static DEVICE_ATTR_RO_NAMED(cal_trigg_right_index, "calibrate_trigger_index");

static struct go_cal_cfg_attr cal_joy_right = {
	SET_JOYSTICK_CFG, CALDEV_JOYSTICK
};
LEGO_CAL_DEVICE_ATTR(cal_joy_right, "calibrate_joystick", JOYSTICK_CALIBRATE,
		     RIGHT_CONTROLLER, index);
static DEVICE_ATTR_RO_NAMED(cal_joy_right_index, "calibrate_joystick_index");

static struct go_cal_cfg_attr cal_gyro_right = {
	SET_GYRO_CFG, CALDEV_GYROSCOPE
};
LEGO_CAL_DEVICE_ATTR(cal_gyro_right, "calibrate_gyro", GYRO_CALIBRATE,
		     RIGHT_CONTROLLER, index);
static DEVICE_ATTR_RO_NAMED(cal_gyro_right_index, "calibrate_gyro_index");

static struct go_cfg_attr cal_trigg_right_status = { GET_CAL_STATUS };
LEGO_DEVICE_STATUS_ATTR(cal_trigg_right_status, "calibrate_trigger_status",
			RIGHT_CONTROLLER, CALDEV_TRIGGER);

static struct go_cfg_attr cal_joy_right_status = { GET_CAL_STATUS };
LEGO_DEVICE_STATUS_ATTR(cal_joy_right_status, "calibrate_joystick_status",
			RIGHT_CONTROLLER, CALDEV_JOYSTICK);

static struct go_cfg_attr cal_gyro_right_status = { GET_CAL_STATUS };
LEGO_DEVICE_STATUS_ATTR(cal_gyro_right_status, "calibrate_gyro_status",
			RIGHT_CONTROLLER, CALDEV_GYROSCOPE);

static struct attribute *right_gamepad_attrs[] = {
	&dev_attr_auto_sleep_time_right.attr,
	&dev_attr_auto_sleep_time_right_range.attr,
	&dev_attr_cal_gyro_right.attr,
	&dev_attr_cal_gyro_right_index.attr,
	&dev_attr_cal_gyro_right_status.attr,
	&dev_attr_cal_joy_right.attr,
	&dev_attr_cal_joy_right_index.attr,
	&dev_attr_cal_joy_right_status.attr,
	&dev_attr_cal_trigg_right.attr,
	&dev_attr_cal_trigg_right_index.attr,
	&dev_attr_cal_trigg_right_status.attr,
	&dev_attr_imu_bypass_right.attr,
	&dev_attr_imu_bypass_right_index.attr,
	&dev_attr_imu_enabled_right.attr,
	&dev_attr_imu_enabled_right_index.attr,
	&dev_attr_reset_right.attr,
	&dev_attr_rumble_mode_right.attr,
	&dev_attr_rumble_mode_right_index.attr,
	&dev_attr_rumble_notification_right.attr,
	&dev_attr_rumble_notification_right_index.attr,
	&dev_attr_version_hardware_right.attr,
	&dev_attr_version_firmware_right.attr,
	&dev_attr_version_gen_right.attr,
	&dev_attr_version_product_right.attr,
	&dev_attr_version_protocol_right.attr,
	NULL,
};

static const struct attribute_group right_gamepad_attr_group = {
	.name = "right_handle",
	.attrs = right_gamepad_attrs,
};

/* Touchpad */
static struct go_cfg_attr touchpad_enabled = { FEATURE_TOUCHPAD_ENABLE };
LEGO_DEVICE_ATTR_RW(touchpad_enabled, "enabled", UNSPECIFIED, index,
		    feature_status);
static DEVICE_ATTR_RO_NAMED(touchpad_enabled_index, "enabled_index");

static struct go_cfg_attr touchpad_vibration_enabled = { TP_VIBRATION_ENABLE };
LEGO_DEVICE_ATTR_RW(touchpad_vibration_enabled, "vibration_enabled", UNSPECIFIED,
		    index, motor_config);
static DEVICE_ATTR_RO_NAMED(touchpad_vibration_enabled_index,
			    "vibration_enabled_index");

static struct go_cfg_attr touchpad_vibration_intensity = { TP_VIBRATION_INTENSITY };
LEGO_DEVICE_ATTR_RW(touchpad_vibration_intensity, "vibration_intensity",
		    UNSPECIFIED, index, motor_config);
static DEVICE_ATTR_RO_NAMED(touchpad_vibration_intensity_index,
			    "vibration_intensity_index");

static struct attribute *touchpad_attrs[] = {
	&dev_attr_touchpad_enabled.attr,
	&dev_attr_touchpad_enabled_index.attr,
	&dev_attr_touchpad_vibration_enabled.attr,
	&dev_attr_touchpad_vibration_enabled_index.attr,
	&dev_attr_touchpad_vibration_intensity.attr,
	&dev_attr_touchpad_vibration_intensity_index.attr,
	NULL,
};

static const struct attribute_group touchpad_attr_group = {
	.name = "touchpad",
	.attrs = touchpad_attrs,
};

static ssize_t legacy_bool_show(struct go_cfg_drvdata *drvdata, char *buf,
				enum legacy_feature feat, u8 val, u8 on)
{
	if (!test_bit(feat, &drvdata->legacy_features))
		return -ENODEV;

	if (val == on)
		return sysfs_emit(buf, "%s\n", enabled_status_text[FEATURE_ENABLED]);

	if (val == on - 1)
		return sysfs_emit(buf, "%s\n", enabled_status_text[FEATURE_DISABLED]);

	return -ENODEV;
}

static int legacy_bool_parse(const char *buf, u8 on, u8 *out)
{
	int ret = sysfs_match_string(enabled_status_text, buf);

	if (ret < 0)
		return ret;

	if (ret == FEATURE_UNKNOWN)
		return -EINVAL;

	*out = ret == FEATURE_ENABLED ? on : on - 1;
	return 0;
}

/* Legacy (2023) FPS mode attributes */
static ssize_t legacy_fps_switch_status_show(struct device *dev,
					     struct device_attribute *attr,
					     char *buf)
{
	struct go_cfg_drvdata *drvdata = hid_get_drvdata(to_hid_device(dev));
	u8 content[1] = { RIGHT_CONTROLLER };
	int ret;

	ret = hid_go_legacy_request(drvdata->hdev, LEGACY_FPS_SWITCH, 0x01,
				    content, sizeof(content), 0, 0);
	if (ret)
		return ret;

	if (!test_bit(LFEAT_FPS_SWITCH, &drvdata->legacy_features))
		return -ENODEV;

	/* Raw 0 = gamepad, 1 = fps; the text table is one-based. */
	if (drvdata->legacy_fps_switch + 1 >= ARRAY_SIZE(fps_switch_text))
		return -ENODEV;

	return sysfs_emit(buf, "%s\n",
			  fps_switch_text[drvdata->legacy_fps_switch + 1]);
}

static ssize_t legacy_fps_mode_show(struct device *dev,
				    struct device_attribute *attr, char *buf)
{
	struct go_cfg_drvdata *drvdata = hid_get_drvdata(to_hid_device(dev));
	u8 dev_byte = UNSPECIFIED;
	int ret;

	ret = hid_go_legacy_request(drvdata->hdev, LEGACY_FPS_MODE, 0x01,
				    &dev_byte, sizeof(dev_byte), 0, 0);
	if (ret)
		return ret;

	if (!test_bit(LFEAT_FPS_MODE, &drvdata->legacy_features))
		return -ENODEV;

	return sysfs_emit(buf, "%u\n", drvdata->legacy_fps_mode);
}

static ssize_t legacy_fps_mode_store(struct device *dev,
				     struct device_attribute *attr,
				     const char *buf, size_t count)
{
	struct go_cfg_drvdata *drvdata = hid_get_drvdata(to_hid_device(dev));
	u8 content[2] = { UNSPECIFIED };
	int ret;

	ret = kstrtou8(buf, 10, &content[1]);
	if (ret)
		return ret;

	if (content[1] < 1 || content[1] > 4)
		return -EINVAL;

	ret = hid_go_legacy_request(drvdata->hdev, LEGACY_FPS_MODE, 0x02,
				    content, sizeof(content), 0, 0);
	if (ret)
		return ret;

	drvdata->legacy_fps_mode = content[1];
	set_bit(LFEAT_FPS_MODE, &drvdata->legacy_features);

	return count;
}

static ssize_t legacy_fps_mode_index_show(struct device *dev,
					  struct device_attribute *attr,
					  char *buf)
{
	return sysfs_emit(buf, "1 2 3 4\n");
}

static DEVICE_ATTR_RO_NAMED(legacy_fps_switch_status, "fps_switch_status");
static DEVICE_ATTR_RW_NAMED(legacy_fps_mode, "fps_mode");
static DEVICE_ATTR_RO_NAMED(legacy_fps_mode_index, "fps_mode_index");

/* Legacy (2023) mouse DPI attributes */
static int legacy_dpi_get_list(struct go_cfg_drvdata *drvdata)
{
	u8 dev_byte = RIGHT_CONTROLLER;

	if (test_bit(LFEAT_DPI_LIST, &drvdata->legacy_features))
		return 0;

	return hid_go_legacy_request(drvdata->hdev, LEGACY_DPI, 0x02, &dev_byte,
				     sizeof(dev_byte), 0, 0);
}

static ssize_t legacy_fps_mode_dpi_show(struct device *dev,
					struct device_attribute *attr, char *buf)
{
	struct go_cfg_drvdata *drvdata = hid_get_drvdata(to_hid_device(dev));
	u8 dev_byte = RIGHT_CONTROLLER;
	int ret;

	ret = hid_go_legacy_request(drvdata->hdev, LEGACY_DPI, 0x01, &dev_byte,
				    sizeof(dev_byte), 0, 0);
	if (ret)
		return ret;

	if (!test_bit(LFEAT_DPI, &drvdata->legacy_features))
		return -ENODEV;

	return sysfs_emit(buf, "%u\n", drvdata->legacy_dpi_current);
}

static ssize_t legacy_fps_mode_dpi_store(struct device *dev,
					 struct device_attribute *attr,
					 const char *buf, size_t count)
{
	struct go_cfg_drvdata *drvdata = hid_get_drvdata(to_hid_device(dev));
	u8 content[5] = { RIGHT_CONTROLLER };
	bool valid = false;
	u32 value;
	int i, ret;

	ret = kstrtou32(buf, 10, &value);
	if (ret)
		return ret;

	ret = legacy_dpi_get_list(drvdata);
	if (ret)
		return ret;

	for (i = 0; i < ARRAY_SIZE(drvdata->legacy_dpi_values); i++) {
		if (drvdata->legacy_dpi_values[i] == value) {
			valid = true;
			break;
		}
	}

	if (!valid)
		return -EINVAL;

	put_unaligned_be32(value, &content[1]);

	ret = hid_go_legacy_request(drvdata->hdev, LEGACY_DPI, 0x03, content,
				    sizeof(content), 0, 0);
	if (ret)
		return ret;

	drvdata->legacy_dpi_current = value;
	set_bit(LFEAT_DPI, &drvdata->legacy_features);

	return count;
}

static ssize_t legacy_fps_mode_dpi_index_show(struct device *dev,
					      struct device_attribute *attr,
					      char *buf)
{
	struct go_cfg_drvdata *drvdata = hid_get_drvdata(to_hid_device(dev));
	ssize_t count = 0;
	int i, ret;

	ret = legacy_dpi_get_list(drvdata);
	if (ret)
		return ret;

	if (!test_bit(LFEAT_DPI_LIST, &drvdata->legacy_features))
		return -ENODEV;

	for (i = 0; i < ARRAY_SIZE(drvdata->legacy_dpi_values); i++)
		count += sysfs_emit_at(buf, count, "%u ",
				       drvdata->legacy_dpi_values[i]);

	if (count)
		buf[count - 1] = '\n';

	return count;
}

static DEVICE_ATTR_RW_NAMED(legacy_fps_mode_dpi, "fps_mode_dpi");
static DEVICE_ATTR_RO_NAMED(legacy_fps_mode_dpi_index, "fps_mode_dpi_index");

/* Legacy (2023) touchpad attributes */
static ssize_t legacy_touchpad_show(struct device *dev,
				    struct device_attribute *attr, char *buf)
{
	struct go_cfg_drvdata *drvdata = hid_get_drvdata(to_hid_device(dev));
	u8 dev_byte = LEFT_CONTROLLER;
	int ret;

	ret = hid_go_legacy_request(drvdata->hdev, LEGACY_TOUCHPAD, 0x01,
				    &dev_byte, sizeof(dev_byte), 0, 0);
	if (ret)
		return ret;

	return legacy_bool_show(drvdata, buf, LFEAT_TOUCHPAD,
				drvdata->legacy_touchpad, 1);
}

static ssize_t legacy_touchpad_store(struct device *dev,
				     struct device_attribute *attr,
				     const char *buf, size_t count)
{
	struct go_cfg_drvdata *drvdata = hid_get_drvdata(to_hid_device(dev));
	u8 content[2] = { UNSPECIFIED };
	int ret;

	ret = legacy_bool_parse(buf, 1, &content[1]);
	if (ret)
		return ret;

	ret = hid_go_legacy_request(drvdata->hdev, LEGACY_TOUCHPAD, 0x02,
				    content, sizeof(content), 0, 0);
	if (ret)
		return ret;

	drvdata->legacy_touchpad = content[1];
	set_bit(LFEAT_TOUCHPAD, &drvdata->legacy_features);

	return count;
}

static DEVICE_ATTR_RW_NAMED(legacy_touchpad, "enabled");

static struct attribute *legacy_touchpad_attrs[] = {
	&dev_attr_legacy_touchpad.attr,
	NULL,
};

static const struct attribute_group legacy_touchpad_attr_group = {
	.name = "touchpad",
	.attrs = legacy_touchpad_attrs,
};

/* Legacy (2023) gyro calibration attribute (auto-completes via event) */
static ssize_t legacy_calibrate_gyro_show(struct device *dev,
					  struct device_attribute *attr,
					  char *buf, enum dev_type device_type)
{
	struct go_cfg_drvdata *drvdata = hid_get_drvdata(to_hid_device(dev));
	u8 state = drvdata->legacy_gyro_cal_state[device_type];

	if (!test_bit(device_type == LEFT_CONTROLLER ? LFEAT_GYRO_CAL_LEFT :
						       LFEAT_GYRO_CAL_RIGHT,
		      &drvdata->legacy_features))
		return -ENODEV;

	if (state >= ARRAY_SIZE(legacy_cal_state_text))
		return -ENODEV;

	return sysfs_emit(buf, "%s\n", legacy_cal_state_text[state]);
}

static ssize_t legacy_calibrate_gyro_store(struct device *dev,
					   struct device_attribute *attr,
					   const char *buf, size_t count,
					   enum dev_type device_type)
{
	struct go_cfg_drvdata *drvdata = hid_get_drvdata(to_hid_device(dev));
	u8 content[1] = { device_type };
	bool start = false;
	const char *group;
	u8 command_id;
	int ret;

	if (sysfs_streq(buf, "start")) {
		command_id = LEGACY_GYRO_CAL;
		start = true;
	} else if (sysfs_streq(buf, "stop")) {
		command_id = LEGACY_GYRO_CAL_STOP;
	} else {
		return -EINVAL;
	}

	/* Stop with nothing active fails with code 02 (maps to an error). */
	ret = hid_go_legacy_request(drvdata->hdev, command_id, 0x01, content,
				    sizeof(content), device_type,
				    CMD_MATCH_DEV);
	if (ret)
		return ret;

	drvdata->legacy_gyro_cal_state[device_type] = start ? 1 : 0;
	set_bit(device_type == LEFT_CONTROLLER ? LFEAT_GYRO_CAL_LEFT :
						 LFEAT_GYRO_CAL_RIGHT,
			&drvdata->legacy_features);

	group = device_type == LEFT_CONTROLLER ? "left_gamepad" : "right_gamepad";
	sysfs_notify(&drvdata->hdev->dev.kobj, group, "calibrate_gyro");

	return count;
}

#define LEGO_LEGACY_GYRO_CAL_ATTR(_name, _attrname, _dtype)                \
	static ssize_t _name##_show(struct device *dev,                    \
				    struct device_attribute *attr, char *buf)    \
	{                                                                   \
		return legacy_calibrate_gyro_show(dev, attr, buf, _dtype);       \
	}                                                                   \
	static ssize_t _name##_store(struct device *dev,                     \
				     struct device_attribute *attr,            \
				     const char *buf, size_t count)            \
	{                                                                   \
		return legacy_calibrate_gyro_store(dev, attr, buf, count,        \
						   _dtype);                        \
	}                                                                   \
	static DEVICE_ATTR_RW_NAMED(_name, _attrname)

LEGO_LEGACY_GYRO_CAL_ATTR(legacy_calibrate_gyro_left, "calibrate_gyro",
			  LEFT_CONTROLLER);
LEGO_LEGACY_GYRO_CAL_ATTR(legacy_calibrate_gyro_right, "calibrate_gyro",
			  RIGHT_CONTROLLER);

/* Legacy (2023) battery and connection attributes */
static ssize_t legacy_battery_show(struct device *dev,
				   struct device_attribute *attr, char *buf,
				   enum dev_type device_type)
{
	struct go_cfg_drvdata *drvdata = hid_get_drvdata(to_hid_device(dev));

	if (!test_bit(device_type == LEFT_CONTROLLER ? LFEAT_BATTERY_LEFT :
							LFEAT_BATTERY_RIGHT,
		      &drvdata->legacy_features))
		return -ENODEV;

	return sysfs_emit(buf, "%u\n",
			  drvdata->legacy_battery[device_type]);
}

#define LEGO_LEGACY_STATE_ATTR(_name, _attrname, _dtype, _fn)              \
	static ssize_t _name##_show(struct device *dev,                    \
				    struct device_attribute *attr, char *buf)    \
	{                                                                   \
		return _fn##_show(dev, attr, buf, _dtype);                     \
	}                                                                   \
	static DEVICE_ATTR_RO_NAMED(_name, _attrname)

LEGO_LEGACY_STATE_ATTR(legacy_battery_left, "battery", LEFT_CONTROLLER,
		       legacy_battery);
LEGO_LEGACY_STATE_ATTR(legacy_battery_right, "battery", RIGHT_CONTROLLER,
		       legacy_battery);

static ssize_t legacy_connection_show(struct device *dev,
				      struct device_attribute *attr, char *buf,
				      enum dev_type device_type)
{
	struct go_cfg_drvdata *drvdata = hid_get_drvdata(to_hid_device(dev));

	if (!test_bit(device_type == LEFT_CONTROLLER ? LFEAT_LINK_LEFT :
						       LFEAT_LINK_RIGHT,
		      &drvdata->legacy_features))
		return -ENODEV;

	/* Raw link code; only the attached value 0x02 is verified. */
	return sysfs_emit(buf, "%u\n", drvdata->legacy_link[device_type]);
}

LEGO_LEGACY_STATE_ATTR(legacy_connection_left, "connection", LEFT_CONTROLLER,
		       legacy_connection);
LEGO_LEGACY_STATE_ATTR(legacy_connection_right, "connection", RIGHT_CONTROLLER,
		       legacy_connection);

/* Legacy (2023) stick calibration attribute (three-state flow) */
static ssize_t legacy_calibrate_stick_show(struct device *dev,
					   struct device_attribute *attr,
					   char *buf, enum dev_type device_type)
{
	struct go_cfg_drvdata *drvdata = hid_get_drvdata(to_hid_device(dev));
	u8 state = drvdata->legacy_cal_state[device_type];

	if (!test_bit(device_type == LEFT_CONTROLLER ? LFEAT_CAL_LEFT :
						      LFEAT_CAL_RIGHT,
		      &drvdata->legacy_features))
		return -ENODEV;

	if (state >= ARRAY_SIZE(legacy_cal_state_text))
		return -ENODEV;

	return sysfs_emit(buf, "%s\n", legacy_cal_state_text[state]);
}

static ssize_t legacy_calibrate_stick_store(struct device *dev,
					    struct device_attribute *attr,
					    const char *buf, size_t count,
					    enum dev_type device_type)
{
	struct go_cfg_drvdata *drvdata = hid_get_drvdata(to_hid_device(dev));
	u8 content[1] = { device_type };
	const char *group;
	u8 command_id, sub_cmd;
	int ret;

	ret = sysfs_match_string(legacy_cal_mode_text, buf);
	if (ret >= 0) {
		command_id = LEGACY_CAL;
		sub_cmd = ret + 1;
	} else if (sysfs_streq(buf, "stop")) {
		command_id = LEGACY_CAL_STOP;
		sub_cmd = drvdata->legacy_cal_mode ? drvdata->legacy_cal_mode : 1;
	} else {
		return -EINVAL;
	}

	/* The MCU answers with status 01 when accepted; fail codes map to errno. */
	ret = hid_go_legacy_request(drvdata->hdev, command_id, sub_cmd,
				    content, sizeof(content), device_type,
				    CMD_MATCH_DEV);
	if (ret)
		return ret;

	if (command_id == LEGACY_CAL) {
		drvdata->legacy_cal_mode = sub_cmd;
		drvdata->legacy_cal_state[device_type] = 1;
	} else {
		drvdata->legacy_cal_state[device_type] = 0;
	}

	set_bit(device_type == LEFT_CONTROLLER ? LFEAT_CAL_LEFT :
						LFEAT_CAL_RIGHT,
			&drvdata->legacy_features);

	group = device_type == LEFT_CONTROLLER ? "left_gamepad" : "right_gamepad";
	sysfs_notify(&drvdata->hdev->dev.kobj, group, "calibrate_stick");

	return count;
}

#define LEGO_LEGACY_CAL_ATTR(_name, _attrname, _dtype)                    \
	static ssize_t _name##_show(struct device *dev,                     \
				    struct device_attribute *attr, char *buf)   \
	{                                                                  \
		return legacy_calibrate_stick_show(dev, attr, buf, _dtype);     \
	}                                                                  \
	static ssize_t _name##_store(struct device *dev,                    \
				     struct device_attribute *attr,           \
				     const char *buf, size_t count)           \
	{                                                                  \
		return legacy_calibrate_stick_store(dev, attr, buf, count,      \
						    _dtype);                     \
	}                                                                  \
	static DEVICE_ATTR_RW_NAMED(_name, _attrname)

LEGO_LEGACY_CAL_ATTR(legacy_calibrate_stick_left, "calibrate_stick",
		     LEFT_CONTROLLER);
LEGO_LEGACY_CAL_ATTR(legacy_calibrate_stick_right, "calibrate_stick",
		     RIGHT_CONTROLLER);

/* Legacy (2023) trigger deadzone attributes */
static ssize_t legacy_trigg_show(struct device *dev,
				 struct device_attribute *attr, char *buf,
				 enum dev_type device_type, bool margin)
{
	struct go_cfg_drvdata *drvdata = hid_get_drvdata(to_hid_device(dev));
	u8 dev_byte = device_type;
	enum legacy_feature feat;
	int ret;

	ret = hid_go_legacy_request(drvdata->hdev, LEGACY_TRIGGER_DZ, 0x02,
				    &dev_byte, sizeof(dev_byte), device_type,
				    CMD_MATCH_DEV);
	if (ret)
		return ret;

	feat = device_type == LEFT_CONTROLLER ? LFEAT_TRIGG_DZ_LEFT :
					       LFEAT_TRIGG_DZ_RIGHT;

	if (!test_bit(feat, &drvdata->legacy_features))
		return -ENODEV;

	if (margin)
		return sysfs_emit(buf, "%u\n",
				  drvdata->legacy_trigg_margin[device_type]);

	return sysfs_emit(buf, "%u\n", drvdata->legacy_trigg_dz[device_type]);
}

static ssize_t legacy_trigg_store(struct device *dev,
				struct device_attribute *attr,
				const char *buf, size_t count,
				enum dev_type device_type, bool margin)
{
	struct go_cfg_drvdata *drvdata = hid_get_drvdata(to_hid_device(dev));
	u8 content[3] = { device_type };
	int ret;

	if (!test_bit(device_type == LEFT_CONTROLLER ? LFEAT_TRIGG_DZ_LEFT :
					      LFEAT_TRIGG_DZ_RIGHT,
		      &drvdata->legacy_features))
		return -ENODEV;

	content[1] = drvdata->legacy_trigg_dz[device_type];
	content[2] = drvdata->legacy_trigg_margin[device_type];

	ret = kstrtou8(buf, 10, margin ? &content[2] : &content[1]);
	if (ret)
		return ret;

	ret = hid_go_legacy_request(drvdata->hdev, LEGACY_TRIGGER_DZ, 0x01,
				    content, sizeof(content), 0, 0);
	if (ret)
		return ret;

	drvdata->legacy_trigg_dz[device_type] = content[1];
	drvdata->legacy_trigg_margin[device_type] = content[2];

	return count;
}

#define LEGO_LEGACY_TRIGG_ATTR(_name, _attrname, _dtype, _margin)           \
	static ssize_t _name##_show(struct device *dev,                      \
				    struct device_attribute *attr, char *buf)    \
	{                                                                   \
		return legacy_trigg_show(dev, attr, buf, _dtype, _margin);       \
	}                                                                   \
	static ssize_t _name##_store(struct device *dev,                     \
				     struct device_attribute *attr,            \
				     const char *buf, size_t count)            \
	{                                                                   \
		return legacy_trigg_store(dev, attr, buf, count, _dtype,         \
					   _margin);                              \
	}                                                                   \
	static DEVICE_ATTR_RW_NAMED(_name, _attrname)

LEGO_LEGACY_TRIGG_ATTR(legacy_trigg_dz_left, "trigger_deadzone",
		       LEFT_CONTROLLER, false);
LEGO_LEGACY_TRIGG_ATTR(legacy_trigg_margin_left, "trigger_deadzone_margin",
		       LEFT_CONTROLLER, true);
LEGO_LEGACY_TRIGG_ATTR(legacy_trigg_dz_right, "trigger_deadzone",
		       RIGHT_CONTROLLER, false);
LEGO_LEGACY_TRIGG_ATTR(legacy_trigg_margin_right, "trigger_deadzone_margin",
		       RIGHT_CONTROLLER, true);

/* Legacy (2023) RGB attributes, registered on the LED device */
static struct go_cfg_drvdata *legacy_led_drvdata(struct device *dev)
{
	struct led_classdev *led_cdev = dev_get_drvdata(dev);

	return container_of(lcdev_to_mccdev(led_cdev), struct go_cfg_drvdata,
			    led_mc);
}

static ssize_t legacy_rgb_enabled_show(struct device *dev,
				       struct device_attribute *attr, char *buf)
{
	struct go_cfg_drvdata *drvdata = legacy_led_drvdata(dev);

	return legacy_bool_show(drvdata, buf, LFEAT_RGB_EN,
				drvdata->legacy_rgb_en, 1);
}

static ssize_t legacy_rgb_enabled_store(struct device *dev,
					struct device_attribute *attr,
					const char *buf, size_t count)
{
	struct go_cfg_drvdata *drvdata = legacy_led_drvdata(dev);
	u8 content[2] = { UNSPECIFIED };
	int ret;

	ret = legacy_bool_parse(buf, 1, &content[1]);
	if (ret)
		return ret;

	ret = hid_go_legacy_request(drvdata->hdev, LEGACY_RGB_ENABLE, 0x02,
				    content, sizeof(content), 0, 0);
	if (ret)
		return ret;

	drvdata->legacy_rgb_en = content[1];
	set_bit(LFEAT_RGB_EN, &drvdata->legacy_features);

	return count;
}

static ssize_t legacy_rgb_effect_show(struct device *dev,
				      struct device_attribute *attr, char *buf)
{
	struct go_cfg_drvdata *drvdata = legacy_led_drvdata(dev);
	u8 effect;

	if (!test_bit(LFEAT_RGB_PROFILE, &drvdata->legacy_features))
		return -ENODEV;

	/* Legacy effect values are the shared enum indices plus one. */
	if (drvdata->rgb_effect < 1)
		return -ENODEV;

	effect = drvdata->rgb_effect - 1;
	if (effect >= ARRAY_SIZE(rgb_effect_text))
		return -ENODEV;

	return sysfs_emit(buf, "%s\n", rgb_effect_text[effect]);
}

static ssize_t legacy_rgb_effect_store(struct device *dev,
				       struct device_attribute *attr,
				       const char *buf, size_t count)
{
	struct go_cfg_drvdata *drvdata = legacy_led_drvdata(dev);
	struct led_classdev *led_cdev = dev_get_drvdata(dev);
	u8 effect;
	int ret;

	ret = sysfs_match_string(rgb_effect_text, buf);
	if (ret < 0)
		return ret;

	effect = ret + 1;

	ret = legacy_rgb_set_profile(drvdata, effect, led_cdev->brightness);
	if (ret)
		return ret;

	drvdata->rgb_effect = effect;
	set_bit(LFEAT_RGB_PROFILE, &drvdata->legacy_features);

	return count;
}

static ssize_t legacy_rgb_effect_index_show(struct device *dev,
					    struct device_attribute *attr,
					    char *buf)
{
	ssize_t count = 0;
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(rgb_effect_text); i++)
		count += sysfs_emit_at(buf, count, "%s ", rgb_effect_text[i]);

	if (count)
		buf[count - 1] = '\n';

	return count;
}

static ssize_t legacy_rgb_quick_enable_show(struct device *dev,
					    struct device_attribute *attr,
					    char *buf)
{
	struct go_cfg_drvdata *drvdata = legacy_led_drvdata(dev);

	return legacy_bool_show(drvdata, buf, LFEAT_RGB_QUICK_EN,
				drvdata->legacy_rgb_quick_en, 1);
}

static ssize_t legacy_rgb_quick_enable_store(struct device *dev,
					     struct device_attribute *attr,
					     const char *buf, size_t count)
{
	struct go_cfg_drvdata *drvdata = legacy_led_drvdata(dev);
	u8 content[2] = { UNSPECIFIED };
	int ret;

	ret = legacy_bool_parse(buf, 1, &content[1]);
	if (ret)
		return ret;

	ret = hid_go_legacy_request(drvdata->hdev, LEGACY_RGB_ENABLE, 0x03,
				    content, sizeof(content), 0, 0);
	if (ret)
		return ret;

	drvdata->legacy_rgb_quick_en = content[1];
	set_bit(LFEAT_RGB_QUICK_EN, &drvdata->legacy_features);

	return count;
}

static ssize_t legacy_rgb_quick_effect_show(struct device *dev,
					    struct device_attribute *attr,
					    char *buf)
{
	struct go_cfg_drvdata *drvdata = legacy_led_drvdata(dev);

	if (!test_bit(LFEAT_RGB_QUICK, &drvdata->legacy_features))
		return -ENODEV;

	return sysfs_emit(buf, "profile %u\n", drvdata->legacy_rgb_quick_id);
}

static ssize_t legacy_rgb_quick_effect_store(struct device *dev,
					     struct device_attribute *attr,
					     const char *buf, size_t count)
{
	struct go_cfg_drvdata *drvdata = legacy_led_drvdata(dev);
	u8 content[2] = { UNSPECIFIED };
	int ret;

	ret = kstrtou8(buf, 10, &content[1]);
	if (ret)
		return ret;

	if (content[1] < 1 || content[1] > 2)
		return -EINVAL;

	ret = hid_go_legacy_request(drvdata->hdev, LEGACY_RGB_QUICK, 0x02,
				    content, sizeof(content), 0, 0);
	if (ret)
		return ret;

	drvdata->legacy_rgb_quick_id = content[1];
	set_bit(LFEAT_RGB_QUICK, &drvdata->legacy_features);

	return count;
}

static ssize_t legacy_rgb_quick_effect_index_show(struct device *dev,
						  struct device_attribute *attr,
						  char *buf)
{
	return sysfs_emit(buf, "1 2\n");
}

static DEVICE_ATTR_RW_NAMED(legacy_rgb_enabled, "enabled");
static DEVICE_ATTR_RW_NAMED(legacy_rgb_effect, "effect");
static DEVICE_ATTR_RO_NAMED(legacy_rgb_effect_index, "effect_index");
static DEVICE_ATTR_RW_NAMED(legacy_rgb_quick_enable, "quick_enable");
static DEVICE_ATTR_RW_NAMED(legacy_rgb_quick_effect, "quick_effect");
static DEVICE_ATTR_RO_NAMED(legacy_rgb_quick_effect_index, "quick_effect_index");

static struct attribute *legacy_rgb_attrs[] = {
	&dev_attr_legacy_rgb_effect.attr,
	&dev_attr_legacy_rgb_effect_index.attr,
	&dev_attr_legacy_rgb_enabled.attr,
	&dev_attr_legacy_rgb_quick_enable.attr,
	&dev_attr_legacy_rgb_quick_effect.attr,
	&dev_attr_legacy_rgb_quick_effect_index.attr,
	NULL,
};

static const struct attribute_group legacy_rgb_attr_group = {
	.attrs = legacy_rgb_attrs,
};

/* Legacy (2023) gyro attributes */
static ssize_t legacy_gyro_show(struct device *dev,
				struct device_attribute *attr, char *buf,
				enum dev_type device_type)
{
	struct go_cfg_drvdata *drvdata = hid_get_drvdata(to_hid_device(dev));
	u8 dev_byte = device_type;
	enum legacy_feature feat;
	int ret;

	ret = hid_go_legacy_request(drvdata->hdev, LEGACY_GYRO, 0x01, &dev_byte,
				    sizeof(dev_byte), device_type, CMD_MATCH_DEV);
	if (ret)
		return ret;

	feat = device_type == LEFT_CONTROLLER ? LFEAT_GYRO_LEFT :
					       LFEAT_GYRO_RIGHT;

	return legacy_bool_show(drvdata, buf, feat,
				drvdata->legacy_gyro_status[device_type], 1);
}

static ssize_t legacy_gyro_store(struct device *dev,
				 struct device_attribute *attr,
				 const char *buf, size_t count,
				 enum dev_type device_type)
{
	struct go_cfg_drvdata *drvdata = hid_get_drvdata(to_hid_device(dev));
	u8 content[2] = { device_type };
	int ret;

	ret = legacy_bool_parse(buf, 1, &content[1]);
	if (ret)
		return ret;

	ret = hid_go_legacy_request(drvdata->hdev, LEGACY_GYRO, 0x02, content,
				    sizeof(content), 0, 0);
	if (ret)
		return ret;

	drvdata->legacy_gyro_status[device_type] = content[1];
	set_bit(device_type == LEFT_CONTROLLER ? LFEAT_GYRO_LEFT :
						LFEAT_GYRO_RIGHT,
			&drvdata->legacy_features);

	return count;
}

static ssize_t legacy_sensor_data_show(struct device *dev,
				       struct device_attribute *attr, char *buf,
				       enum dev_type device_type)
{
	struct go_cfg_drvdata *drvdata = hid_get_drvdata(to_hid_device(dev));
	u8 dev_byte = device_type;
	enum legacy_feature feat;
	int ret;

	ret = hid_go_legacy_request(drvdata->hdev, LEGACY_GYRO, 0x08, &dev_byte,
				    sizeof(dev_byte), device_type, CMD_MATCH_DEV);
	if (ret)
		return ret;

	feat = device_type == LEFT_CONTROLLER ? LFEAT_SENSOR_DATA_LEFT :
					       LFEAT_SENSOR_DATA_RIGHT;

	return legacy_bool_show(drvdata, buf, feat,
				drvdata->legacy_sensor_data[device_type], 2);
}

static ssize_t legacy_sensor_data_store(struct device *dev,
					struct device_attribute *attr,
					const char *buf, size_t count,
					enum dev_type device_type)
{
	struct go_cfg_drvdata *drvdata = hid_get_drvdata(to_hid_device(dev));
	u8 content[2] = { device_type };
	int ret;

	ret = legacy_bool_parse(buf, 2, &content[1]);
	if (ret)
		return ret;

	ret = hid_go_legacy_request(drvdata->hdev, LEGACY_GYRO, 0x07, content,
				    sizeof(content), 0, 0);
	if (ret)
		return ret;

	drvdata->legacy_sensor_data[device_type] = content[1];
	set_bit(device_type == LEFT_CONTROLLER ? LFEAT_SENSOR_DATA_LEFT :
						LFEAT_SENSOR_DATA_RIGHT,
			&drvdata->legacy_features);

	return count;
}

#define LEGO_LEGACY_GYRO_ATTR(_name, _attrname, _dtype, _fn)              \
	static ssize_t _name##_show(struct device *dev,                    \
				    struct device_attribute *attr, char *buf)    \
	{                                                                   \
		return _fn##_show(dev, attr, buf, _dtype);                     \
	}                                                                   \
	static ssize_t _name##_store(struct device *dev,                     \
				     struct device_attribute *attr,            \
				     const char *buf, size_t count)            \
	{                                                                   \
		return _fn##_store(dev, attr, buf, count, _dtype);             \
	}                                                                   \
	static DEVICE_ATTR_RW_NAMED(_name, _attrname)

LEGO_LEGACY_GYRO_ATTR(legacy_gyro_left, "imu_enabled", LEFT_CONTROLLER,
		      legacy_gyro);
LEGO_LEGACY_GYRO_ATTR(legacy_gyro_right, "imu_enabled", RIGHT_CONTROLLER,
		      legacy_gyro);
LEGO_LEGACY_GYRO_ATTR(legacy_sensor_left, "sensor_data", LEFT_CONTROLLER,
		      legacy_sensor_data);
LEGO_LEGACY_GYRO_ATTR(legacy_sensor_right, "sensor_data", RIGHT_CONTROLLER,
		      legacy_sensor_data);

/* Legacy (2023) layout and mode attributes */
static ssize_t legacy_swap_show(struct go_cfg_drvdata *drvdata, char *buf,
				enum legacy_feature feat, u8 mode)
{
	if (!test_bit(feat, &drvdata->legacy_features))
		return -ENODEV;

	switch (mode) {
	case 1:
		return sysfs_emit(buf, "%s\n", enabled_status_text[FEATURE_DISABLED]);
	case 2:
		return sysfs_emit(buf, "%s\n", enabled_status_text[FEATURE_ENABLED]);
	default:
		return -ENODEV;
	}
}

static ssize_t legacy_abxy_show(struct device *dev,
				struct device_attribute *attr, char *buf)
{
	struct go_cfg_drvdata *drvdata = hid_get_drvdata(to_hid_device(dev));

	return legacy_swap_show(drvdata, buf, LFEAT_ABXY,
				drvdata->legacy_abxy_mode);
}

static ssize_t legacy_legion_show(struct device *dev,
				  struct device_attribute *attr, char *buf)
{
	struct go_cfg_drvdata *drvdata = hid_get_drvdata(to_hid_device(dev));

	return legacy_swap_show(drvdata, buf, LFEAT_LEGION,
				drvdata->legacy_legion_mode);
}

static ssize_t legacy_abxy_store(struct device *dev,
				 struct device_attribute *attr,
				 const char *buf, size_t count)
{
	struct go_cfg_drvdata *drvdata = hid_get_drvdata(to_hid_device(dev));
	u8 content[2] = { RIGHT_CONTROLLER };
	int ret;

	ret = sysfs_match_string(enabled_status_text, buf);
	if (ret < 0)
		return ret;

	if (ret == FEATURE_UNKNOWN)
		return -EINVAL;

	content[1] = ret == FEATURE_ENABLED ? 2 : 1;

	ret = hid_go_legacy_request(drvdata->hdev, LEGACY_LAYOUT, 0x02,
				    content, sizeof(content), 0, 0);
	if (ret)
		return ret;

	drvdata->legacy_abxy_mode = content[1];
	set_bit(LFEAT_ABXY, &drvdata->legacy_features);

	return count;
}

static ssize_t legacy_legion_store(struct device *dev,
				   struct device_attribute *attr,
				   const char *buf, size_t count)
{
	struct go_cfg_drvdata *drvdata = hid_get_drvdata(to_hid_device(dev));
	u8 content[2] = { USB_MCU };
	int ret;

	ret = sysfs_match_string(enabled_status_text, buf);
	if (ret < 0)
		return ret;

	if (ret == FEATURE_UNKNOWN)
		return -EINVAL;

	content[1] = ret == FEATURE_ENABLED ? 2 : 1;

	ret = hid_go_legacy_request(drvdata->hdev, LEGACY_LAYOUT, 0x04,
				    content, sizeof(content), 0, 0);
	if (ret)
		return ret;

	drvdata->legacy_legion_mode = content[1];
	set_bit(LFEAT_LEGION, &drvdata->legacy_features);

	return count;
}

static ssize_t legacy_gamepad_mode_show(struct device *dev,
					struct device_attribute *attr, char *buf)
{
	struct go_cfg_drvdata *drvdata = hid_get_drvdata(to_hid_device(dev));

	if (drvdata->gp_mode >= ARRAY_SIZE(gamepad_mode_text))
		return -ENODEV;

	return sysfs_emit(buf, "%s\n", gamepad_mode_text[drvdata->gp_mode]);
}

static ssize_t legacy_gamepad_mode_index_show(struct device *dev,
					      struct device_attribute *attr,
					      char *buf)
{
	ssize_t count = 0;
	unsigned int i;

	for (i = 1; i < ARRAY_SIZE(gamepad_mode_text); i++)
		count += sysfs_emit_at(buf, count, "%s ", gamepad_mode_text[i]);

	if (count)
		buf[count - 1] = '\n';

	return count;
}

static DEVICE_ATTR_RW_NAMED(legacy_abxy, "abxy_swap");
static DEVICE_ATTR_RW_NAMED(legacy_legion, "legion_swap");
static DEVICE_ATTR_RO_NAMED(legacy_gamepad_mode, "gamepad_mode");
static DEVICE_ATTR_RO_NAMED(legacy_gamepad_mode_index, "gamepad_mode_index");

/* Legacy (2023) factory reset, one attribute per storage domain */
static ssize_t legacy_reset_store(struct device *dev,
				  struct device_attribute *attr,
				  const char *buf, size_t count,
				  enum dev_type device_type)
{
	struct go_cfg_drvdata *drvdata = hid_get_drvdata(to_hid_device(dev));
	u8 content[1] = { device_type };
	u8 val;
	int ret;

	/* Same convention as Go 2: write 1 to trigger the reset. */
	ret = kstrtou8(buf, 10, &val);
	if (ret)
		return ret;

	if (val != GO_GP_RESET_SUCCESS)
		return -EINVAL;

	/* The MCU only accepts per-device resets; dev=00 is rejected. */
	ret = hid_go_legacy_request(drvdata->hdev, LEGACY_RESET, 0x01, content,
				    sizeof(content), 0, 0);
	if (ret)
		return ret;

	/* The reset is asynchronous; settings revert seconds after the ack.
	 * Wait out the settle window and refresh the cached state.
	 */
	msleep(GO_LEGACY_RESET_SETTLE_MS);
	hid_go_legacy_cfg_setup(drvdata);

	return count;
}

#define LEGO_LEGACY_RESET_ATTR(_name, _attrname, _dtype)                   \
	static ssize_t _name##_store(struct device *dev,                   \
				     struct device_attribute *attr,            \
				     const char *buf, size_t count)            \
	{                                                                   \
		return legacy_reset_store(dev, attr, buf, count, _dtype);       \
	}                                                                   \
	static DEVICE_ATTR_WO_NAMED(_name, _attrname)

LEGO_LEGACY_RESET_ATTR(legacy_reset_mcu, "reset", USB_MCU);
LEGO_LEGACY_RESET_ATTR(legacy_reset_tx, "reset", TX_DONGLE);
LEGO_LEGACY_RESET_ATTR(legacy_reset_left, "reset", LEFT_CONTROLLER);
LEGO_LEGACY_RESET_ATTR(legacy_reset_right, "reset", RIGHT_CONTROLLER);

/* Legacy (2023) auto-sleep attributes */
static ssize_t legacy_auto_sleep_show(struct device *dev,
				      struct device_attribute *attr, char *buf,
				      enum dev_type device_type)
{
	struct go_cfg_drvdata *drvdata = hid_get_drvdata(to_hid_device(dev));
	enum legacy_feature feat;
	u8 dev_byte = device_type;
	int ret;

	if (device_type == LEFT_CONTROLLER)
		feat = LFEAT_AUTO_SLEEP_LEFT;
	else
		feat = LFEAT_AUTO_SLEEP_RIGHT;

	ret = hid_go_legacy_request(drvdata->hdev, LEGACY_GET_AUTO_SLEEP_TIME,
				    0x01, &dev_byte, sizeof(dev_byte),
				    device_type, CMD_MATCH_DEV);
	if (ret)
		return ret;

	if (!test_bit(feat, &drvdata->legacy_features))
		return -ENODEV;

	if (device_type == LEFT_CONTROLLER)
		return sysfs_emit(buf, "%u\n", drvdata->gp_left_auto_sleep_time);

	return sysfs_emit(buf, "%u\n", drvdata->gp_right_auto_sleep_time);
}

static ssize_t legacy_auto_sleep_store(struct device *dev,
				       struct device_attribute *attr,
				       const char *buf, size_t count,
				       enum dev_type device_type)
{
	struct go_cfg_drvdata *drvdata = hid_get_drvdata(to_hid_device(dev));
	u8 content[2] = { device_type };
	int ret;

	ret = kstrtou8(buf, 10, &content[1]);
	if (ret)
		return ret;

	ret = hid_go_legacy_request(drvdata->hdev, LEGACY_SET_AUTO_SLEEP_TIME,
				    0x01, content, sizeof(content), 0, 0);
	if (ret)
		return ret;

	if (device_type == LEFT_CONTROLLER)
		drvdata->gp_left_auto_sleep_time = content[1];
	else
		drvdata->gp_right_auto_sleep_time = content[1];

	return count;
}

static ssize_t legacy_auto_sleep_left_range_show(struct device *dev,
						 struct device_attribute *attr,
						 char *buf)
{
	return sysfs_emit(buf, "0-255\n");
}

static ssize_t legacy_auto_sleep_right_range_show(struct device *dev,
						  struct device_attribute *attr,
						  char *buf)
{
	return sysfs_emit(buf, "0-255\n");
}

#define LEGO_LEGACY_AUTO_SLEEP_ATTR(_name, _dtype)                    \
	static ssize_t _name##_show(struct device *dev,                \
				    struct device_attribute *attr, char *buf) \
	{                                                              \
		return legacy_auto_sleep_show(dev, attr, buf, _dtype);   \
	}                                                              \
	static ssize_t _name##_store(struct device *dev,               \
				     struct device_attribute *attr,      \
				     const char *buf, size_t count)      \
	{                                                              \
		return legacy_auto_sleep_store(dev, attr, buf, count,     \
					       _dtype);                   \
	}                                                              \
	static DEVICE_ATTR_RW_NAMED(_name, "auto_sleep_time")

LEGO_LEGACY_AUTO_SLEEP_ATTR(legacy_auto_sleep_left, LEFT_CONTROLLER);
LEGO_LEGACY_AUTO_SLEEP_ATTR(legacy_auto_sleep_right, RIGHT_CONTROLLER);
static DEVICE_ATTR_RO_NAMED(legacy_auto_sleep_left_range,
			    "auto_sleep_time_range");
static DEVICE_ATTR_RO_NAMED(legacy_auto_sleep_right_range,
			    "auto_sleep_time_range");

/* Legacy (2023) version attributes */
static ssize_t legacy_version_show(struct device *dev,
				   struct device_attribute *attr, char *buf,
				   enum dev_type device_type,
				   enum legacy_version_index index)
{
	struct go_cfg_drvdata *drvdata = hid_get_drvdata(to_hid_device(dev));

	if (device_type < USB_MCU || device_type > RIGHT_CONTROLLER)
		return -EINVAL;

	/* Pairs with the release in the version event handler. */
	if (!smp_load_acquire(&drvdata->legacy_version_ready[device_type]))
		return -ENODEV;

	return sysfs_emit(buf, "%x\n",
			  drvdata->legacy_version[device_type][index]);
}

#define LEGO_LEGACY_VERSION_ATTR(_name, _attrname, _dtype, _vindex)         \
	static ssize_t _name##_show(struct device *dev,                      \
				    struct device_attribute *attr, char *buf) \
	{                                                                    \
		return legacy_version_show(dev, attr, buf, _dtype, _vindex);  \
	}                                                                    \
	static DEVICE_ATTR_RO_NAMED(_name, _attrname)

LEGO_LEGACY_VERSION_ATTR(legacy_product_mcu, "product_version", USB_MCU,
			 LEGACY_VER_PRODUCT);
LEGO_LEGACY_VERSION_ATTR(legacy_protocol_mcu, "protocol_version", USB_MCU,
			 LEGACY_VER_PROTOCOL);
LEGO_LEGACY_VERSION_ATTR(legacy_firmware_mcu, "firmware_version", USB_MCU,
			 LEGACY_VER_FIRMWARE);

static struct attribute *legacy_mcu_attrs[] = {
	&dev_attr_legacy_abxy.attr,
	&dev_attr_legacy_reset_mcu.attr,
	&dev_attr_legacy_fps_mode.attr,
	&dev_attr_legacy_fps_mode_index.attr,
	&dev_attr_legacy_fps_switch_status.attr,
	&dev_attr_legacy_fps_mode_dpi.attr,
	&dev_attr_legacy_fps_mode_dpi_index.attr,
	&dev_attr_legacy_gamepad_mode.attr,
	&dev_attr_legacy_gamepad_mode_index.attr,
	&dev_attr_legacy_legion.attr,
	&dev_attr_legacy_product_mcu.attr,
	&dev_attr_legacy_protocol_mcu.attr,
	&dev_attr_legacy_firmware_mcu.attr,
	NULL,
};

static const struct attribute_group legacy_mcu_attr_group = {
	.attrs = legacy_mcu_attrs,
};

LEGO_LEGACY_VERSION_ATTR(legacy_product_tx, "product_version", TX_DONGLE,
			 LEGACY_VER_PRODUCT);
LEGO_LEGACY_VERSION_ATTR(legacy_protocol_tx, "protocol_version", TX_DONGLE,
			 LEGACY_VER_PROTOCOL);
LEGO_LEGACY_VERSION_ATTR(legacy_firmware_tx, "firmware_version", TX_DONGLE,
			 LEGACY_VER_FIRMWARE);

static struct attribute *legacy_tx_dongle_attrs[] = {
	&dev_attr_legacy_product_tx.attr,
	&dev_attr_legacy_reset_tx.attr,
	&dev_attr_legacy_protocol_tx.attr,
	&dev_attr_legacy_firmware_tx.attr,
	NULL,
};

static const struct attribute_group legacy_tx_dongle_attr_group = {
	.name = "tx_dongle",
	.attrs = legacy_tx_dongle_attrs,
};

LEGO_LEGACY_VERSION_ATTR(legacy_product_left, "product_version",
			 LEFT_CONTROLLER, LEGACY_VER_PRODUCT);
LEGO_LEGACY_VERSION_ATTR(legacy_protocol_left, "protocol_version",
			 LEFT_CONTROLLER, LEGACY_VER_PROTOCOL);
LEGO_LEGACY_VERSION_ATTR(legacy_firmware_left, "firmware_version",
			 LEFT_CONTROLLER, LEGACY_VER_FIRMWARE);

static struct attribute *legacy_left_gamepad_attrs[] = {
	&dev_attr_legacy_auto_sleep_left.attr,
	&dev_attr_legacy_battery_left.attr,
	&dev_attr_legacy_calibrate_gyro_left.attr,
	&dev_attr_legacy_connection_left.attr,
	&dev_attr_legacy_auto_sleep_left_range.attr,
	&dev_attr_legacy_gyro_left.attr,
	&dev_attr_legacy_product_left.attr,
	&dev_attr_legacy_reset_left.attr,
	&dev_attr_legacy_sensor_left.attr,
	&dev_attr_legacy_calibrate_stick_left.attr,
	&dev_attr_legacy_trigg_dz_left.attr,
	&dev_attr_legacy_trigg_margin_left.attr,
	&dev_attr_legacy_protocol_left.attr,
	&dev_attr_legacy_firmware_left.attr,
	NULL,
};

static const struct attribute_group legacy_left_attr_group = {
	.name = "left_handle",
	.attrs = legacy_left_gamepad_attrs,
};

LEGO_LEGACY_VERSION_ATTR(legacy_product_right, "product_version",
			 RIGHT_CONTROLLER, LEGACY_VER_PRODUCT);
LEGO_LEGACY_VERSION_ATTR(legacy_protocol_right, "protocol_version",
			 RIGHT_CONTROLLER, LEGACY_VER_PROTOCOL);
LEGO_LEGACY_VERSION_ATTR(legacy_firmware_right, "firmware_version",
			 RIGHT_CONTROLLER, LEGACY_VER_FIRMWARE);

static struct attribute *legacy_right_gamepad_attrs[] = {
	&dev_attr_legacy_auto_sleep_right.attr,
	&dev_attr_legacy_battery_right.attr,
	&dev_attr_legacy_calibrate_gyro_right.attr,
	&dev_attr_legacy_connection_right.attr,
	&dev_attr_legacy_auto_sleep_right_range.attr,
	&dev_attr_legacy_gyro_right.attr,
	&dev_attr_legacy_product_right.attr,
	&dev_attr_legacy_reset_right.attr,
	&dev_attr_legacy_sensor_right.attr,
	&dev_attr_legacy_calibrate_stick_right.attr,
	&dev_attr_legacy_trigg_dz_right.attr,
	&dev_attr_legacy_trigg_margin_right.attr,
	&dev_attr_legacy_protocol_right.attr,
	&dev_attr_legacy_firmware_right.attr,
	NULL,
};

static const struct attribute_group legacy_right_attr_group = {
	.name = "right_handle",
	.attrs = legacy_right_gamepad_attrs,
};

static const struct attribute_group *legacy_top_level_attr_groups[] = {
	&legacy_mcu_attr_group,
	&legacy_tx_dongle_attr_group,
	&legacy_left_attr_group,
	&legacy_right_attr_group,
	&legacy_touchpad_attr_group,
	NULL,
};

static const struct attribute_group *top_level_attr_groups[] = {
	&mcu_attr_group,	  &tx_dongle_attr_group,
	&left_gamepad_attr_group, &right_gamepad_attr_group,
	&touchpad_attr_group,	  NULL,
};

/* RGB */
static struct go_cfg_attr rgb_enabled = { FEATURE_LIGHT_ENABLE };

LEGO_DEVICE_ATTR_RW(rgb_enabled, "enabled", UNSPECIFIED, index, feature_status);
static DEVICE_ATTR_RO_NAMED(rgb_effect_index, "effect_index");
static DEVICE_ATTR_RO_NAMED(rgb_enabled_index, "enabled_index");
static DEVICE_ATTR_RO_NAMED(rgb_mode_index, "mode_index");
static DEVICE_ATTR_RO_NAMED(rgb_profile_range, "profile_range");
static DEVICE_ATTR_RO_NAMED(rgb_speed_range, "speed_range");
static DEVICE_ATTR_RW_NAMED(rgb_effect, "effect");
static DEVICE_ATTR_RW_NAMED(rgb_mode, "mode");
static DEVICE_ATTR_RW_NAMED(rgb_profile, "profile");
static DEVICE_ATTR_RW_NAMED(rgb_speed, "speed");

static struct attribute *go_rgb_attrs[] = {
	&dev_attr_rgb_effect.attr,
	&dev_attr_rgb_effect_index.attr,
	&dev_attr_rgb_enabled.attr,
	&dev_attr_rgb_enabled_index.attr,
	&dev_attr_rgb_mode.attr,
	&dev_attr_rgb_mode_index.attr,
	&dev_attr_rgb_profile.attr,
	&dev_attr_rgb_profile_range.attr,
	&dev_attr_rgb_speed.attr,
	&dev_attr_rgb_speed_range.attr,
	NULL,
};

static struct attribute_group rgb_attr_group = {
	.attrs = go_rgb_attrs,
};

static struct mc_subled go_rgb_subled_info[] = {
	{
		.color_index = LED_COLOR_ID_RED,
		.brightness = 0x50,
		.intensity = 0x24,
		.channel = 0x1,
	},
	{
		.color_index = LED_COLOR_ID_GREEN,
		.brightness = 0x50,
		.intensity = 0x22,
		.channel = 0x2,
	},
	{
		.color_index = LED_COLOR_ID_BLUE,
		.brightness = 0x50,
		.intensity = 0x99,
		.channel = 0x3,
	},
};

static void hid_go_legacy_cfg_setup(struct go_cfg_drvdata *drvdata)
{
	u8 dev;

	for (dev = USB_MCU; dev <= RIGHT_CONTROLLER; dev++)
		hid_go_legacy_get_warn(drvdata, LEGACY_VERSION, 0x01, dev,
				       CMD_MATCH_DEV, "version");

	for (dev = LEFT_CONTROLLER; dev <= RIGHT_CONTROLLER; dev++) {
		hid_go_legacy_get_warn(drvdata, LEGACY_GET_AUTO_SLEEP_TIME,
				       0x01, dev, CMD_MATCH_DEV,
				       "auto-sleep time");

		hid_go_legacy_get_warn(drvdata, LEGACY_GYRO, 0x01, dev,
				       CMD_MATCH_DEV, "gyro status");

		hid_go_legacy_get_warn(drvdata, LEGACY_GYRO, 0x08, dev,
				       CMD_MATCH_DEV, "gyro sensor data");

		hid_go_legacy_get_warn(drvdata, LEGACY_TRIGGER_DZ, 0x02, dev,
				       CMD_MATCH_DEV, "trigger deadzone");
	}

	hid_go_legacy_get_warn(drvdata, LEGACY_FPS_SWITCH, 0x01,
			       RIGHT_CONTROLLER, 0, "FPS switch status");
	hid_go_legacy_get_warn(drvdata, LEGACY_FPS_MODE, 0x01, UNSPECIFIED, 0,
			       "FPS mode");

	hid_go_legacy_get_warn(drvdata, LEGACY_RGB_ENABLE, 0x01, UNSPECIFIED,
			       0, "RGB enable");
	hid_go_legacy_get_warn(drvdata, LEGACY_RGB_ENABLE, 0x04, UNSPECIFIED,
			       0, "RGB quick enable");
	hid_go_legacy_get_warn(drvdata, LEGACY_RGB_PROFILE, 0x01, UNSPECIFIED,
			       0, "RGB profile");
	hid_go_legacy_get_warn(drvdata, LEGACY_RGB_QUICK, 0x01, UNSPECIFIED, 0,
			       "RGB quick effect");

	hid_go_legacy_get_warn(drvdata, LEGACY_DPI, 0x01, RIGHT_CONTROLLER, 0,
			       "mouse DPI");
	hid_go_legacy_get_warn(drvdata, LEGACY_DPI, 0x02, RIGHT_CONTROLLER, 0,
			       "mouse DPI list");

	hid_go_legacy_get_warn(drvdata, LEGACY_TOUCHPAD, 0x01, LEFT_CONTROLLER,
			       0, "touchpad state");

	/* ABXY layout lives in right-pad storage; legion swap in the MCU. */
	hid_go_legacy_get_warn(drvdata, LEGACY_LAYOUT, 0x01, RIGHT_CONTROLLER,
			       0, "ABXY layout");
	hid_go_legacy_get_warn(drvdata, LEGACY_LAYOUT, 0x03, USB_MCU, 0,
			       "legion swap");
}

static void cfg_setup(struct work_struct *work)
{
	struct go_cfg_drvdata *drvdata = container_of(work, struct go_cfg_drvdata,
						      go_cfg_setup.work);
	int i, ret;

	if (drvdata->legacy) {
		hid_go_legacy_cfg_setup(drvdata);

		ret = sysfs_create_groups(&drvdata->hdev->dev.kobj,
					  legacy_top_level_attr_groups);
		if (ret)
			dev_err(&drvdata->hdev->dev,
				"Failed to create legacy configuration attributes: %i\n",
				ret);

		ret = devm_led_classdev_multicolor_register(&drvdata->hdev->dev,
							    &drvdata->led_mc);
		if (ret) {
			dev_err(&drvdata->hdev->dev,
				"Failed to create RGB device: %i\n", ret);
			return;
		}

		/* The legacy colour fields are 8 bits wide. The LED class falls
		 * back to max_brightness for the per colour maximum, which
		 * would clamp writes the device accepts.
		 */
		for (i = 0; i < drvdata->led_mc.num_colors; i++)
			drvdata->led_mc.subled_info[i].max_intensity = U8_MAX;

		ret = devm_device_add_group(drvdata->led_mc.led_cdev.dev,
					    &legacy_rgb_attr_group);
		if (ret)
			dev_err(&drvdata->hdev->dev,
				"Failed to create legacy RGB attributes: %i\n",
				ret);
		return;
	}

	/* MCU Version Attrs */
	ret = mcu_property_out(drvdata->hdev, MCU_CONFIG_DATA, GET_VERSION_DATA,
			       PRODUCT_VERSION, USB_MCU, NULL, 0);
	if (ret < 0) {
		dev_err(&drvdata->hdev->dev,
			"Failed to retrieve USB_MCU Product Version: %i\n", ret);
		return;
	}

	ret = mcu_property_out(drvdata->hdev, MCU_CONFIG_DATA, GET_VERSION_DATA,
			       PROTOCOL_VERSION, USB_MCU, NULL, 0);
	if (ret < 0) {
		dev_err(&drvdata->hdev->dev,
			"Failed to retrieve USB_MCU Protocol Version: %i\n", ret);
		return;
	}

	ret = mcu_property_out(drvdata->hdev, MCU_CONFIG_DATA, GET_VERSION_DATA,
			       FIRMWARE_VERSION, USB_MCU, NULL, 0);
	if (ret < 0) {
		dev_err(&drvdata->hdev->dev,
			"Failed to retrieve USB_MCU Firmware Version: %i\n", ret);
		return;
	}

	ret = mcu_property_out(drvdata->hdev, MCU_CONFIG_DATA, GET_VERSION_DATA,
			       HARDWARE_VERSION, USB_MCU, NULL, 0);
	if (ret < 0) {
		dev_err(&drvdata->hdev->dev,
			"Failed to retrieve USB_MCU Hardware Version: %i\n", ret);
		return;
	}

	ret = mcu_property_out(drvdata->hdev, MCU_CONFIG_DATA, GET_VERSION_DATA,
			       HARDWARE_GENERATION, USB_MCU, NULL, 0);
	if (ret < 0) {
		dev_err(&drvdata->hdev->dev,
			"Failed to retrieve USB_MCU Hardware Generation: %i\n", ret);
		return;
	}

	/* TX Dongle Version Attrs */
	ret = mcu_property_out(drvdata->hdev, MCU_CONFIG_DATA, GET_VERSION_DATA,
			       PRODUCT_VERSION, TX_DONGLE, NULL, 0);
	if (ret < 0) {
		dev_err(&drvdata->hdev->dev,
			"Failed to retrieve TX_DONGLE Product Version: %i\n", ret);
		return;
	}

	ret = mcu_property_out(drvdata->hdev, MCU_CONFIG_DATA, GET_VERSION_DATA,
			       PROTOCOL_VERSION, TX_DONGLE, NULL, 0);
	if (ret < 0) {
		dev_err(&drvdata->hdev->dev,
			"Failed to retrieve TX_DONGLE Protocol Version: %i\n", ret);
		return;
	}

	ret = mcu_property_out(drvdata->hdev, MCU_CONFIG_DATA, GET_VERSION_DATA,
			       FIRMWARE_VERSION, TX_DONGLE, NULL, 0);
	if (ret < 0) {
		dev_err(&drvdata->hdev->dev,
			"Failed to retrieve TX_DONGLE Firmware Version: %i\n", ret);
		return;
	}

	ret = mcu_property_out(drvdata->hdev, MCU_CONFIG_DATA, GET_VERSION_DATA,
			       HARDWARE_VERSION, TX_DONGLE, NULL, 0);
	if (ret < 0) {
		dev_err(&drvdata->hdev->dev,
			"Failed to retrieve TX_DONGLE Hardware Version: %i\n", ret);
		return;
	}

	ret = mcu_property_out(drvdata->hdev, MCU_CONFIG_DATA, GET_VERSION_DATA,
			       HARDWARE_GENERATION, TX_DONGLE, NULL, 0);
	if (ret < 0) {
		dev_err(&drvdata->hdev->dev,
			"Failed to retrieve TX_DONGLE Hardware Generation: %i\n", ret);
		return;
	}

	/* Left Handle Version Attrs */
	ret = mcu_property_out(drvdata->hdev, MCU_CONFIG_DATA, GET_VERSION_DATA,
			       PRODUCT_VERSION, LEFT_CONTROLLER, NULL, 0);
	if (ret < 0) {
		dev_err(&drvdata->hdev->dev,
			"Failed to retrieve LEFT_CONTROLLER Product Version: %i\n", ret);
		return;
	}

	ret = mcu_property_out(drvdata->hdev, MCU_CONFIG_DATA, GET_VERSION_DATA,
			       PROTOCOL_VERSION, LEFT_CONTROLLER, NULL, 0);
	if (ret < 0) {
		dev_err(&drvdata->hdev->dev,
			"Failed to retrieve LEFT_CONTROLLER Protocol Version: %i\n", ret);
		return;
	}

	ret = mcu_property_out(drvdata->hdev, MCU_CONFIG_DATA, GET_VERSION_DATA,
			       FIRMWARE_VERSION, LEFT_CONTROLLER, NULL, 0);
	if (ret < 0) {
		dev_err(&drvdata->hdev->dev,
			"Failed to retrieve LEFT_CONTROLLER Firmware Version: %i\n", ret);
		return;
	}

	ret = mcu_property_out(drvdata->hdev, MCU_CONFIG_DATA, GET_VERSION_DATA,
			       HARDWARE_VERSION, LEFT_CONTROLLER, NULL, 0);
	if (ret < 0) {
		dev_err(&drvdata->hdev->dev,
			"Failed to retrieve LEFT_CONTROLLER Hardware Version: %i\n", ret);
		return;
	}

	ret = mcu_property_out(drvdata->hdev, MCU_CONFIG_DATA, GET_VERSION_DATA,
			       HARDWARE_GENERATION, LEFT_CONTROLLER, NULL, 0);
	if (ret < 0) {
		dev_err(&drvdata->hdev->dev,
			"Failed to retrieve LEFT_CONTROLLER Hardware Generation: %i\n", ret);
		return;
	}

	/* Right Handle Version Attrs */
	ret = mcu_property_out(drvdata->hdev, MCU_CONFIG_DATA, GET_VERSION_DATA,
			       PRODUCT_VERSION, RIGHT_CONTROLLER, NULL, 0);
	if (ret < 0) {
		dev_err(&drvdata->hdev->dev,
			"Failed to retrieve RIGHT_CONTROLLER Product Version: %i\n", ret);
		return;
	}

	ret = mcu_property_out(drvdata->hdev, MCU_CONFIG_DATA, GET_VERSION_DATA,
			       PROTOCOL_VERSION, RIGHT_CONTROLLER, NULL, 0);
	if (ret < 0) {
		dev_err(&drvdata->hdev->dev,
			"Failed to retrieve RIGHT_CONTROLLER Protocol Version: %i\n", ret);
		return;
	}

	ret = mcu_property_out(drvdata->hdev, MCU_CONFIG_DATA, GET_VERSION_DATA,
			       FIRMWARE_VERSION, RIGHT_CONTROLLER, NULL, 0);
	if (ret < 0) {
		dev_err(&drvdata->hdev->dev,
			"Failed to retrieve RIGHT_CONTROLLER Firmware Version: %i\n", ret);
		return;
	}

	ret = mcu_property_out(drvdata->hdev, MCU_CONFIG_DATA, GET_VERSION_DATA,
			       HARDWARE_VERSION, RIGHT_CONTROLLER, NULL, 0);
	if (ret < 0) {
		dev_err(&drvdata->hdev->dev,
			"Failed to retrieve RIGHT_CONTROLLER Hardware Version: %i\n", ret);
		return;
	}

	ret = mcu_property_out(drvdata->hdev, MCU_CONFIG_DATA, GET_VERSION_DATA,
			       HARDWARE_GENERATION, RIGHT_CONTROLLER, NULL, 0);
	if (ret < 0) {
		dev_err(&drvdata->hdev->dev,
			"Failed to retrieve RIGHT_CONTROLLER Hardware Generation: %i\n", ret);
		return;
	}

	ret = sysfs_create_groups(&drvdata->hdev->dev.kobj, top_level_attr_groups);
	if (ret) {
		dev_err(&drvdata->hdev->dev,
			"Failed to create gamepad configuration attributes: %i\n", ret);
		return;
	}

	ret = devm_led_classdev_multicolor_register(&drvdata->hdev->dev,
						    &drvdata->led_mc);
	if (ret) {
		dev_err(&drvdata->hdev->dev, "Failed to create RGB device: %i\n",
			ret);
		return;
	}

	ret = devm_device_add_group(drvdata->led_mc.led_cdev.dev, &rgb_attr_group);
	if (ret) {
		dev_err(&drvdata->hdev->dev,
			"Failed to create RGB configuration attributes: %i\n", ret);
		return;
	}
}

static int hid_go_cfg_probe(struct hid_device *hdev,
			    const struct hid_device_id *_id)
{
	struct go_cfg_drvdata *drvdata = hid_get_drvdata(hdev);
	int ret;

	/* Device is hardwired and name is guaranteed to be unique */
	drvdata->led_mc.led_cdev.name = "go:rgb:joystick_rings";
	drvdata->led_mc.led_cdev.color = LED_COLOR_ID_RGB;
	drvdata->led_mc.led_cdev.brightness = 0x50;
	drvdata->led_mc.led_cdev.max_brightness = 0x64;
	drvdata->led_mc.led_cdev.brightness_set = hid_go_brightness_set;
	drvdata->led_mc.num_colors = ARRAY_SIZE(go_rgb_subled_info);
	drvdata->led_mc.subled_info = devm_kmemdup(&hdev->dev, go_rgb_subled_info,
					  sizeof(go_rgb_subled_info), GFP_KERNEL);
	if (!drvdata->led_mc.subled_info)
		return -ENOMEM;

	/* Executing calls prior to returning from probe will lock the MCU. Schedule
	 * initial data call after probe has completed and MCU can accept calls.
	 */
	INIT_DELAYED_WORK(&drvdata->go_cfg_setup, &cfg_setup);
	ret = schedule_delayed_work(&drvdata->go_cfg_setup, msecs_to_jiffies(2));
	if (!ret) {
		dev_err(&hdev->dev,
			"Failed to schedule startup delayed work\n");
		return -ENODEV;
	}
	return 0;
}

static void hid_go_cfg_remove(struct hid_device *hdev)
{
	struct go_cfg_drvdata *drvdata = hid_get_drvdata(hdev);

	/*
	 * cfg_setup is scheduled from hid_go_cfg_probe() with a 2 ms delay
	 * and dereferences drvdata->hdev.  Drain it here before tearing
	 * down so the workqueue cannot run after hid_destroy_device()'s
	 * put_device() has released the underlying hdev and dereference
	 * a stale drvdata->hdev pointer.
	 */
	cancel_delayed_work_sync(&drvdata->go_cfg_setup);

	guard(mutex)(&drvdata->cfg_mutex);
	if (drvdata->legacy)
		sysfs_remove_groups(&hdev->dev.kobj, legacy_top_level_attr_groups);
	else
		sysfs_remove_groups(&hdev->dev.kobj, top_level_attr_groups);
	hid_hw_close(hdev);
	hid_hw_stop(hdev);
	hid_set_drvdata(hdev, NULL);
}

static int hid_go_probe(struct hid_device *hdev, const struct hid_device_id *id)
{
	struct go_cfg_drvdata *drvdata;
	bool legacy;
	int ret, ep;

	if (!hid_is_usb(hdev))
		return -EINVAL;

	hdev->quirks |= HID_QUIRK_INPUT_PER_APP | HID_QUIRK_MULTI_INPUT;

	ret = hid_parse(hdev);
	if (ret) {
		hid_err(hdev, "Parse failed\n");
		return ret;
	}

	ep = get_endpoint_address(hdev);
	legacy = id->driver_data == GO_GEN_LEGACY;
	if (ep == GO_GP_INTF_IN || (legacy && hid_go_is_config_iface(hdev))) {
		drvdata = devm_kzalloc(&hdev->dev, sizeof(*drvdata), GFP_KERNEL);
		if (!drvdata)
			return -ENOMEM;

		hid_set_drvdata(hdev, drvdata);
		drvdata->legacy = legacy;
		drvdata->hdev = hdev;

		switch (id->product) {
		case USB_DEVICE_ID_LENOVO_LEGION_GO_XINPUT:
			drvdata->gp_mode = XINPUT;
			break;
		case USB_DEVICE_ID_LENOVO_LEGION_GO_DINPUT:
		case USB_DEVICE_ID_LENOVO_LEGION_GO_DUAL_DINPUT:
			drvdata->gp_mode = DINPUT;
			break;
		default:
			drvdata->gp_mode = GAMEPAD_MODE_UNKNOWN;
			break;
		}

		mutex_init(&drvdata->cfg_mutex);
		init_completion(&drvdata->cmd.done);
		spin_lock_init(&drvdata->cmd.lock);
		drvdata->cmd.pending = false;
	}

	ret = hid_hw_start(hdev, HID_CONNECT_DEFAULT);
	if (ret) {
		hid_err(hdev, "Failed to start HID device\n");
		return ret;
	}

	ret = hid_hw_open(hdev);
	if (ret) {
		hid_err(hdev, "Failed to open HID device\n");
		hid_hw_stop(hdev);
		return ret;
	}

	if (ep != GO_GP_INTF_IN) {
		dev_dbg(&hdev->dev, "Started interface %x as generic HID device\n", ep);
		return 0;
	}

	ret = hid_go_cfg_probe(hdev, id);
	if (ret)
		dev_err_probe(&hdev->dev, ret, "Failed to start configuration interface\n");

	dev_dbg(&hdev->dev, "Started Legion Go HID Device: %x\n", ep);

	return ret;
}

static void hid_go_remove(struct hid_device *hdev)
{
	int ep = get_endpoint_address(hdev);

	if (ep <= 0)
		return;

	switch (ep) {
	case GO_GP_INTF_IN:
		hid_go_cfg_remove(hdev);
		break;
	default:
		hid_hw_close(hdev);
		hid_hw_stop(hdev);
		break;
	}
}

static const struct hid_device_id hid_go_devices[] = {
	{ HID_USB_DEVICE(USB_VENDOR_ID_LENOVO,
			 USB_DEVICE_ID_LENOVO_LEGION_GO2_XINPUT) },
	{ HID_USB_DEVICE(USB_VENDOR_ID_LENOVO,
			 USB_DEVICE_ID_LENOVO_LEGION_GO2_DINPUT) },
	{ HID_USB_DEVICE(USB_VENDOR_ID_LENOVO,
			 USB_DEVICE_ID_LENOVO_LEGION_GO2_DUAL_DINPUT) },
	{ HID_USB_DEVICE(USB_VENDOR_ID_LENOVO,
			 USB_DEVICE_ID_LENOVO_LEGION_GO2_FPS) },
	{ HID_USB_DEVICE(USB_VENDOR_ID_LENOVO,
			 USB_DEVICE_ID_LENOVO_LEGION_GO_XINPUT),
	  .driver_data = GO_GEN_LEGACY },
	{ HID_USB_DEVICE(USB_VENDOR_ID_LENOVO,
			 USB_DEVICE_ID_LENOVO_LEGION_GO_DINPUT),
	  .driver_data = GO_GEN_LEGACY },
	{ HID_USB_DEVICE(USB_VENDOR_ID_LENOVO,
			 USB_DEVICE_ID_LENOVO_LEGION_GO_DUAL_DINPUT),
	  .driver_data = GO_GEN_LEGACY },
	{ HID_USB_DEVICE(USB_VENDOR_ID_LENOVO,
			 USB_DEVICE_ID_LENOVO_LEGION_GO_FPS),
	  .driver_data = GO_GEN_LEGACY },
	{}
};
MODULE_DEVICE_TABLE(hid, hid_go_devices);

static struct hid_driver hid_lenovo_go = {
	.name = "hid-lenovo-go",
	.id_table = hid_go_devices,
	.probe = hid_go_probe,
	.remove = hid_go_remove,
	.raw_event = hid_go_raw_event,
};
module_hid_driver(hid_lenovo_go);

MODULE_AUTHOR("Derek J. Clark");
MODULE_DESCRIPTION("HID Driver for Lenovo Legion Go Series Gamepads.");
MODULE_LICENSE("GPL");

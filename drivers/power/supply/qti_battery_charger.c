// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2019-2021, The Linux Foundation. All rights reserved.
 * Copyright (c) 2021-2022, Qualcomm Innovation Center, Inc. All rights reserved.
 */

#define pr_fmt(fmt)	"BATTERY_CHG: %s: " fmt, __func__
#include <linux/string.h>
#include <linux/debugfs.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/extcon-provider.h>
#include <linux/firmware.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/reboot.h>
#include <linux/rpmsg.h>
#include <linux/mutex.h>
#include <linux/math64.h>
#include <linux/spinlock.h>
#include <linux/pm_wakeup.h>
#include <linux/power_supply.h>
#include <linux/soc/qcom/pmic_glink.h>
#include <linux/soc/qcom/battery_charger.h>
#include <linux/fb.h>
#include <linux/ktime.h>
#include <linux/thermal.h>
#include <linux/hwid.h>
#include <drm/mi_disp_notifier.h>
#include "qti_typec_class.h"
#include "qti_battery_taoyao_miev.h"

/*
 * Battery authentication handling is a test knob so both behaviours can be
 * exercised without a rebuild. false (default) keeps this build's behaviour:
 * userspace authentic=0 writes are forced to 1 and the gauge is authenticated
 * at GLINK link-up. true forwards userspace values unchanged and skips the
 * link-up write, i.e. the plain 0211 semantics.
 */
static bool forward_authentic;
module_param(forward_authentic, bool, 0644);
MODULE_PARM_DESC(forward_authentic,
		 "Forward authentic writes unchanged (default: force 1)");

#define MSG_OWNER_BC			32778
#define MSG_TYPE_REQ_RESP		1
#define MSG_TYPE_NOTIFY			2

/* opcode for battery charger */
#define BC_XM_STATUS_GET		0x50
#define BC_XM_STATUS_SET		0x51
#define BC_SET_NOTIFY_REQ		0x04
#define BC_DISABLE_NOTIFY_REQ		0x05
#define BC_NOTIFY_IND			0x07
#define BC_BATTERY_STATUS_GET		0x30
#define BC_BATTERY_STATUS_SET		0x31
#define BC_USB_STATUS_GET		0x32
#define BC_USB_STATUS_SET		0x33
#define BC_WLS_STATUS_GET		0x34
#define BC_WLS_STATUS_SET		0x35
#define BC_SHIP_MODE_REQ_SET		0x36
#define BC_SHUTDOWN_REQ_SET		0x37
#define BC_WLS_FW_CHECK_UPDATE		0x40
#define BC_WLS_FW_PUSH_BUF_REQ		0x41
#define BC_WLS_FW_UPDATE_STATUS_RESP	0x42
#define BC_WLS_FW_PUSH_BUF_RESP		0x43
#define BC_WLS_FW_GET_VERSION		0x44
#define BC_SHUTDOWN_NOTIFY		0x47
#define BC_GENERIC_NOTIFY		0x80

/* Generic definitions */
#define MAX_STR_LEN			128
#define BC_WAIT_TIME_MS			1000
#define WLS_FW_PREPARE_TIME_MS		300
#define WLS_FW_WAIT_TIME_MS		500
#define WLS_FW_UPDATE_TIME_MS		1000
#define WLS_FW_BUF_SIZE			128
#define DEFAULT_RESTRICT_FCC_UA		1000000

#if defined(CONFIG_BQ_FG_1S)
#define BATTERY_DIGEST_LEN 32
#else
#define BATTERY_DIGEST_LEN 20
#endif
#define BATTERY_SS_AUTH_DATA_LEN 4

#define ADAP_TYPE_SDP		1
#define ADAP_TYPE_CDP		3
#define ADAP_TYPE_DCP		2
#define ADAP_TYPE_PD		6

#define USBPD_UVDM_SS_LEN		4
#define USBPD_UVDM_VERIFIED_LEN		1

#define MAX_THERMAL_LEVEL		16

enum uvdm_state {
	USBPD_UVDM_DISCONNECT,
	USBPD_UVDM_CHARGER_VERSION,
	USBPD_UVDM_CHARGER_VOLTAGE,
	USBPD_UVDM_CHARGER_TEMP,
	USBPD_UVDM_SESSION_SEED,
	USBPD_UVDM_AUTHENTICATION,
	USBPD_UVDM_VERIFIED,
	USBPD_UVDM_REMOVE_COMPENSATION,
	USBPD_UVDM_REVERSE_AUTHEN,
	USBPD_UVDM_CONNECT,
};

enum usb_connector_type {
	USB_CONNECTOR_TYPE_TYPEC,
	USB_CONNECTOR_TYPE_MICRO_USB,
};

enum psy_type {
	PSY_TYPE_BATTERY,
	PSY_TYPE_USB,
	PSY_TYPE_WLS,
	PSY_TYPE_XM,
	PSY_TYPE_MAX,
};

enum ship_mode_type {
	SHIP_MODE_PMIC,
	SHIP_MODE_PACK_SIDE,
};

/* property ids */
enum battery_property_id {
	BATT_STATUS,
	BATT_HEALTH,
	BATT_PRESENT,
	BATT_CHG_TYPE,
	BATT_CAPACITY,
	BATT_SOH,
	BATT_VOLT_OCV,
	BATT_VOLT_NOW,
	BATT_VOLT_MAX,
	BATT_CURR_NOW,
	BATT_CHG_CTRL_LIM,
	BATT_CHG_CTRL_LIM_MAX,
	BATT_CONSTANT_CURRENT,
	BATT_TEMP,
	BATT_TECHNOLOGY,
	BATT_CHG_COUNTER,
	BATT_CYCLE_COUNT,
	BATT_CHG_FULL_DESIGN,
	BATT_CHG_FULL,
	BATT_MODEL_NAME,
	BATT_TTF_AVG,
	BATT_TTE_AVG,
	BATT_RESISTANCE,
	BATT_POWER_NOW,
	BATT_POWER_AVG,
	BATT_PROP_MAX,
};

enum usb_property_id {
	USB_ONLINE,
	USB_VOLT_NOW,
	USB_VOLT_MAX,
	USB_CURR_NOW,
	USB_CURR_MAX,
	USB_INPUT_CURR_LIMIT,
	USB_TYPE,
	USB_ADAP_TYPE,
	USB_MOISTURE_DET_EN,
	USB_MOISTURE_DET_STS,
	USB_TEMP,
	USB_REAL_TYPE,
	USB_TYPEC_COMPLIANT,
	USB_SCOPE,
	USB_CONNECTOR_TYPE,
	USB_PROP_MAX,
};

enum wireless_property_id {
	WLS_ONLINE,
	WLS_VOLT_NOW,
	WLS_VOLT_MAX,
	WLS_CURR_NOW,
	WLS_CURR_MAX,
	WLS_TYPE,
	WLS_BOOST_EN,
	WLS_FW_VER,
	WLS_TX_ADAPTER,
	WLS_REGISTER,
	WLS_INPUT_CURR,
	WLS_PROP_MAX,
};

enum xm_property_id {
	XM_PROP_RESISTANCE_ID,
	XM_PROP_VERIFY_DIGEST,
	XM_PROP_CONNECTOR_TEMP,
	XM_PROP_AUTHENTIC,
	XM_PROP_CHIP_OK,
#if defined(CONFIG_DUAL_FUEL_GAUGE)
	XM_PROP_SLAVE_CHIP_OK,
	XM_PROP_SLAVE_AUTHENTIC,
	XM_PROP_FG1_VOL,
	XM_PROP_FG1_SOC,
	XM_PROP_FG1_TEMP,
	XM_PROP_FG1_IBATT,
	XM_PROP_FG2_VOL,
	XM_PROP_FG2_SOC,
	XM_PROP_FG2_TEMP,
	XM_PROP_FG2_IBATT,
	XM_PROP_FG2_QMAX,
	XM_PROP_FG2_RM,
	XM_PROP_FG2_FCC,
	XM_PROP_FG2_SOH,
	XM_PROP_FG2_FCC_SOH,
	XM_PROP_FG2_CYCLE,
	XM_PROP_FG2_FAST_CHARGE,
	XM_PROP_FG2_CURRENT_MAX,
	XM_PROP_FG2_VOL_MAX,
	XM_PROP_FG2_TSIM,
	XM_PROP_FG2_TAMBIENT,
	XM_PROP_FG2_TREMQ,
	XM_PROP_FG2_TFULLQ,
	XM_PROP_IS_OLD_HW,
#endif
	XM_PROP_SOC_DECIMAL,
	XM_PROP_SOC_DECIMAL_RATE,
	XM_PROP_SHUTDOWN_DELAY,
	XM_PROP_VBUS_DISABLE,
	XM_PROP_CC_ORIENTATION,
	XM_PROP_SLAVE_BATT_PRESENT,
#if defined(CONFIG_BQ2597X)
	XM_PROP_BQ2597X_CHIP_OK,
	XM_PROP_BQ2597X_SLAVE_CHIP_OK,
	XM_PROP_BQ2597X_BUS_CURRENT,
	XM_PROP_BQ2597X_SLAVE_BUS_CURRENT,
	XM_PROP_BQ2597X_BUS_DELTA,
	XM_PROP_BQ2597X_BUS_VOLTAGE,
	XM_PROP_BQ2597X_BATTERY_PRESENT,
	XM_PROP_BQ2597X_SLAVE_BATTERY_PRESENT,
	XM_PROP_BQ2597X_BATTERY_VOLTAGE,
	XM_PROP_COOL_MODE,
#endif
	XM_PROP_BT_TRANSFER_START,
	XM_PROP_MASTER_SMB1396_ONLINE,
	XM_PROP_MASTER_SMB1396_IIN,
	XM_PROP_SLAVE_SMB1396_ONLINE,
	XM_PROP_SLAVE_SMB1396_IIN,
	XM_PROP_SMB_IIN_DIFF,
	/* wireless charge infor */
	XM_PROP_TX_MACL,
	XM_PROP_TX_MACH,
	XM_PROP_RX_CRL,
	XM_PROP_RX_CRH,
	XM_PROP_RX_CEP,
	XM_PROP_BT_STATE,
	XM_PROP_REVERSE_CHG_MODE,
	XM_PROP_REVERSE_CHG_STATE,
	XM_PROP_WLS_FW_STATE,
	XM_PROP_RX_VOUT,
	XM_PROP_RX_VRECT,
	XM_PROP_RX_IOUT,
	XM_PROP_TX_ADAPTER,
	XM_PROP_OP_MODE,
	XM_PROP_WLS_DIE_TEMP,
	XM_PROP_WLS_CAR_ADAPTER,
	XM_PROP_WLS_TX_SPEED,
	/**********************/
	XM_PROP_INPUT_SUSPEND,
	XM_PROP_REAL_TYPE,
	/*used for pd authentic*/
	XM_PROP_VERIFY_PROCESS,
	XM_PROP_VDM_CMD_CHARGER_VERSION,
	XM_PROP_VDM_CMD_CHARGER_VOLTAGE,
	XM_PROP_VDM_CMD_CHARGER_TEMP,
	XM_PROP_VDM_CMD_SESSION_SEED,
	XM_PROP_VDM_CMD_AUTHENTICATION,
	XM_PROP_VDM_CMD_VERIFIED,
	XM_PROP_VDM_CMD_REMOVE_COMPENSATION,
	XM_PROP_VDM_CMD_REVERSE_AUTHEN,
	XM_PROP_CURRENT_STATE,
	XM_PROP_ADAPTER_ID,
	XM_PROP_ADAPTER_SVID,
	XM_PROP_PD_VERIFED,
	XM_PROP_PDO2,
	XM_PROP_UVDM_STATE,
	/* use for MI SMART INTERCHG */
	XM_PROP_VDM_CMD_SINK_SOC,
	/*****************/
#if defined(CONFIG_MI_WIRELESS)
	XM_PROP_WLS_BIN,
#endif
	XM_PROP_FASTCHGMODE,
	XM_PROP_APDO_MAX,
	XM_PROP_THERMAL_REMOVE,
	XM_PROP_VOTER_DEBUG,
	XM_PROP_FG_RM,
	XM_PROP_WLSCHARGE_CONTROL_LIMIT,
	XM_PROP_MTBF_CURRENT,
	XM_PROP_FAKE_TEMP,
	XM_PROP_QBG_VBAT,
	XM_PROP_QBG_VPH_PWR,
	XM_PROP_QBG_TEMP,
	XM_PROP_FB_BLANK_STATE,
	XM_PROP_THERMAL_TEMP,
	XM_PROP_TYPEC_MODE,
	XM_PROP_NIGHT_CHARGING,
	XM_PROP_SMART_BATT,
	XM_PROP_FG1_QMAX,
	XM_PROP_FG1_RM,
	XM_PROP_FG1_FCC,
	XM_PROP_FG1_SOH,
	XM_PROP_FG1_FCC_SOH,
	XM_PROP_FG1_CYCLE,
	XM_PROP_FG1_FAST_CHARGE,
	XM_PROP_FG1_CURRENT_MAX,
	XM_PROP_FG1_VOL_MAX,
	XM_PROP_FG1_TSIM,
	XM_PROP_FG1_TAMBIENT,
	XM_PROP_FG1_TREMQ,
	XM_PROP_FG1_TFULLQ,
#ifndef CONFIG_QTI_BATTERY_TAOYAO_STOCK
	XM_PROP_FG_UPDATE_TIME,
#endif
	XM_PROP_SHIPMODE_COUNT_RESET,
	XM_PROP_SPORT_MODE,
#ifdef CONFIG_QTI_BATTERY_TAOYAO_STOCK
	XM_PROP_FG1_RSOC,
	XM_PROP_FG1_AI,
	XM_PROP_LAST_NODE,
#else
	XM_PROP_CELL1_VOLT,
	XM_PROP_CELL2_VOLT,
	XM_PROP_FG_VENDOR_ID,
#endif
	XM_PROP_MAX,
};

enum {
	QTI_POWER_SUPPLY_USB_TYPE_HVDCP = 0x80,
	QTI_POWER_SUPPLY_USB_TYPE_HVDCP_3,
	QTI_POWER_SUPPLY_USB_TYPE_HVDCP_3P5,
	QTI_POWER_SUPPLY_USB_TYPE_USB_FLOAT,
	QTI_POWER_SUPPLY_USB_TYPE_HVDCP_3_CLASSB,
};

struct battery_charger_set_notify_msg {
	struct pmic_glink_hdr	hdr;
	u32			battery_id;
	u32			power_state;
	u32			low_capacity;
	u32			high_capacity;
};

struct battery_charger_notify_msg {
	struct pmic_glink_hdr	hdr;
	u32			notification;
};

struct battery_charger_req_msg {
	struct pmic_glink_hdr	hdr;
	u32			battery_id;
	u32			property_id;
	u32			value;
};

struct battery_charger_resp_msg {
	struct pmic_glink_hdr	hdr;
	u32			property_id;
	u32			value;
	u32			ret_code;
};

struct wls_fw_resp_msg {
	struct pmic_glink_hdr   hdr;
	u32                     property_id;
	u32			value;
	char                    version[MAX_STR_LEN];
};

struct battery_model_resp_msg {
	struct pmic_glink_hdr	hdr;
	u32			property_id;
	char			model[MAX_STR_LEN];
};


struct xm_verify_digest_resp_msg {
	struct pmic_glink_hdr	hdr;
	u32			property_id;
	u8			digest[BATTERY_DIGEST_LEN];
	bool			slave_fg;
};

struct xm_set_wls_bin_req_msg {
  struct pmic_glink_hdr hdr;
  u32 property_id;
  u16 total_length;
  u8 serial_number;
  u8 fw_area;
  u8 wls_fw_bin[MAX_STR_LEN];
};  /* Message */

struct wireless_fw_check_req {
	struct pmic_glink_hdr	hdr;
	u32			fw_version;
	u32			fw_size;
	u32			fw_crc;
};

struct wireless_fw_check_resp {
	struct pmic_glink_hdr	hdr;
	u32			ret_code;
};

struct wireless_fw_push_buf_req {
	struct pmic_glink_hdr	hdr;
	u8			buf[WLS_FW_BUF_SIZE];
	u32			fw_chunk_id;
};

struct wireless_fw_push_buf_resp {
	struct pmic_glink_hdr	hdr;
	u32			fw_update_status;
};

struct wireless_fw_update_status {
	struct pmic_glink_hdr	hdr;
	u32			fw_update_done;
};

struct wireless_fw_get_version_req {
	struct pmic_glink_hdr	hdr;
};

struct wireless_fw_get_version_resp {
	struct pmic_glink_hdr	hdr;
	u32			fw_version;
};

struct battery_charger_ship_mode_req_msg {
	struct pmic_glink_hdr	hdr;
	u32			ship_mode_type;
};

struct battery_charger_shutdown_req_msg {
	struct pmic_glink_hdr	hdr;
};

struct xm_ss_auth_resp_msg {
	struct pmic_glink_hdr	hdr;
	u32			property_id;
	u32			data[BATTERY_SS_AUTH_DATA_LEN];
};

struct psy_state {
	struct power_supply	*psy;
	char			*model;
	char			*version;
	const int		*map;
	u32			*prop;
	u32			prop_count;
	u32			opcode_get;
	u32			opcode_set;
};

/*
 * Battery resilience layer.
 *
 * The ADSP or the pack can publish a placeholder tuple (15 %, 3.700 V, 50.0 C,
 * Warm) or a stuck Cold tuple (25.0 C, Cold, 0 A) that the AP cannot clear.
 * This layer only detects such an episode, holds the last measured value for a
 * short bounded window, re-reads a few times, and counts/logs everything. It
 * never clamps a value, never raises a limit, never invents a temperature and
 * never hides Overheat/Hot.
 */
#define BATT_RES_CAP_HOLD_NS	(120 * NSEC_PER_SEC)
#define BATT_RES_TEMP_HOLD_NS	(20 * NSEC_PER_SEC)
#define BATT_RES_RAW_TTL_NS	(15 * NSEC_PER_SEC)
#define BATT_RES_PROBE_NS	(60 * NSEC_PER_SEC)
#define BATT_RES_PROBE_MAX	3
#define BATT_RES_KICK_NS	(30 * NSEC_PER_SEC)

enum batt_res_kind {
	BATT_RES_NONE = 0,
	BATT_RES_PLACEHOLDER,
	BATT_RES_COLD,
};

struct batt_res_state {
	/* Raw snapshot in canonical ADSP units, and when it was taken. */
	u32	raw_cap;	/* 0.01 %	*/
	u32	raw_uv;		/* uV		*/
	u32	raw_full;	/* uAh		*/
	u32	raw_temp;	/* 0.01 degC	*/
	u32	raw_health;	/* POWER_SUPPLY_HEALTH_* */
	int	raw_i;		/* uA		*/
	u32	raw_cc;		/* uAh		*/
	s64	cap_ns, uv_ns, full_ns, temp_ns, health_ns, i_ns, cc_ns;
	/* Last values published while no fault was active. */
	int	good_cap;
	int	good_uv;
	int	good_temp;	/* 0.01 degC */
	int	good_health;
	bool	have_cap, have_uv, have_temp, have_health;
	/* Episode state. */
	int	kind;
	int	clean;
	s64	episode_ns;
	u64	faults, holds, recoveries, kicks;
	s64	last_fault_ns;
	s64	last_err_ns;
	int	last_err_opcode;
	int	last_err_prop;
	int	last_err_rc;
	/* Bounded re-read probe. */
	s64	last_probe_ns;
	int	probes;
	/* Kick rate limit. */
	s64	last_kick_ns;
};

struct battery_chg_dev {
	struct device			*dev;
	struct class			battery_class;
	struct pmic_glink_client	*client;
	struct typec_role_class		*typec_class;
	struct mutex			rw_lock;
	spinlock_t			ack_lock;
	u32				pending_opcode;
	u32				pending_property;
	bool				pending_has_property;
	bool				request_pending;
	struct completion		ack;
	struct completion		fw_buf_ack;
	struct completion		fw_update_ack;
	struct psy_state		psy_list[PSY_TYPE_MAX];
	struct dentry			*debugfs_dir;
	u8				*digest;
	bool				slave_fg_verify_flag;
	u32				*ss_auth_data;
	/* extcon for VBUS/ID notification for USB for micro USB */
	struct extcon_dev		*extcon;
	u32				*thermal_levels;
	const char			*wls_fw_name;
	int				curr_thermal_level;
	int				applied_thermal_level;
	int				curr_wlsthermal_level;
	int				num_thermal_levels;
	int				num_dt_thermal_levels;
	atomic_t			state;
	struct work_struct		subsys_up_work;
	struct work_struct		usb_type_work;
	struct work_struct		fb_notifier_work;
	int				fake_soc;
	bool				block_tx;
	bool				ship_mode_en;
	bool				debug_battery_detected;
	bool				wls_fw_update_reqd;
	u32				wls_fw_version;
	u16				wls_fw_crc;
	struct notifier_block		reboot_notifier;
	struct notifier_block 		fb_notifier;
	struct notifier_block		shutdown_notifier;
	int				blank_state;
	u32				thermal_fcc_ua;
	u32				restrict_fcc_ua;
	u32				last_fcc_ua;
	u32				usb_icl_ua;
	u32				reverse_chg_flag;
	u32				hw_version_build;
	u32				connector_type;
	u32				usb_prev_mode;
	bool				restrict_chg_en;
	bool				shutdown_delay_en;
	bool				support_wireless_charge;
	bool				support_2s_charging;
	bool				use_charge_counter_soc_calib;
	spinlock_t			soc_lock;
	int				last_soc;
	s64				last_change_ns;
	s64				last_counter_query_ns;
	s64				last_capacity_query_ns;
	s64				last_auth_unlock_ns;
	u32				cached_charge_full;
	u32				cached_charge_counter;
	u32				cached_capacity;
	bool				boot_stabilized;
	bool				boot_provisional;
	bool				gauge_not_ready;
	bool				failsafe_recovering;
	bool				auth_unlock_logged;
	int				boot_highest_soc;
	int				boot_counter_soc;
	int				boot_samples;
	int				boot_zero_count;
	s64				last_volt_query_ns;
	struct delayed_work		xm_prop_change_work;
	struct delayed_work		charger_debug_info_print_work;
	struct delayed_work		boot_soc_work;
	int				resp_ret;
	/* To track the driver initialization and teardown status */
	bool				initialized;
	bool				notify_en;
	bool				removing;
	struct batt_res_state		res;
};

/*
 * Remember the last GLINK error and print it once with the raw tuple that was
 * current at the time. This never changes any state and never takes rw_lock;
 * it runs from the response path and from the write timeout.
 */
static void batt_res_note_err(struct battery_chg_dev *bcdev, int opcode,
			      int prop_id, int rc)
{
	struct batt_res_state *r = &bcdev->res;

	r->last_err_ns = ktime_get_boottime_ns();
	r->last_err_opcode = opcode;
	r->last_err_prop = prop_id;
	r->last_err_rc = rc;

	pr_info_ratelimited("qti_battery_charger: glink error opcode=%#x prop=%d rc=%d (cap=%u uv=%u temp=%u health=%u i=%d cc=%u)\n",
			    opcode, prop_id, rc, r->raw_cap, r->raw_uv,
			    r->raw_temp, r->raw_health, r->raw_i, r->raw_cc);
}

static const int battery_prop_map[BATT_PROP_MAX] = {
	[BATT_STATUS]		= POWER_SUPPLY_PROP_STATUS,
	[BATT_HEALTH]		= POWER_SUPPLY_PROP_HEALTH,
	[BATT_PRESENT]		= POWER_SUPPLY_PROP_PRESENT,
	[BATT_CHG_TYPE]		= POWER_SUPPLY_PROP_CHARGE_TYPE,
	[BATT_CAPACITY]		= POWER_SUPPLY_PROP_CAPACITY,
	[BATT_VOLT_OCV]		= POWER_SUPPLY_PROP_VOLTAGE_OCV,
	[BATT_VOLT_NOW]		= POWER_SUPPLY_PROP_VOLTAGE_NOW,
	[BATT_VOLT_MAX]		= POWER_SUPPLY_PROP_VOLTAGE_MAX,
	[BATT_CURR_NOW]		= POWER_SUPPLY_PROP_CURRENT_NOW,
	[BATT_CHG_CTRL_LIM]	= POWER_SUPPLY_PROP_CHARGE_CONTROL_LIMIT,
	[BATT_CHG_CTRL_LIM_MAX]	= POWER_SUPPLY_PROP_CHARGE_CONTROL_LIMIT_MAX,
	[BATT_CONSTANT_CURRENT]	= POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT,
	[BATT_TEMP]		= POWER_SUPPLY_PROP_TEMP,
	[BATT_TECHNOLOGY]	= POWER_SUPPLY_PROP_TECHNOLOGY,
	[BATT_CHG_COUNTER]	= POWER_SUPPLY_PROP_CHARGE_COUNTER,
	[BATT_CYCLE_COUNT]	= POWER_SUPPLY_PROP_CYCLE_COUNT,
	[BATT_CHG_FULL_DESIGN]	= POWER_SUPPLY_PROP_CHARGE_FULL_DESIGN,
	[BATT_CHG_FULL]		= POWER_SUPPLY_PROP_CHARGE_FULL,
	[BATT_MODEL_NAME]	= POWER_SUPPLY_PROP_MODEL_NAME,
	[BATT_TTF_AVG]		= POWER_SUPPLY_PROP_TIME_TO_FULL_AVG,
	[BATT_TTE_AVG]		= POWER_SUPPLY_PROP_TIME_TO_EMPTY_AVG,
	[BATT_POWER_NOW]	= POWER_SUPPLY_PROP_POWER_NOW,
	[BATT_POWER_AVG]	= POWER_SUPPLY_PROP_POWER_AVG,
};

static const int usb_prop_map[USB_PROP_MAX] = {
	[USB_ONLINE]		= POWER_SUPPLY_PROP_ONLINE,
	[USB_VOLT_NOW]		= POWER_SUPPLY_PROP_VOLTAGE_NOW,
	[USB_VOLT_MAX]		= POWER_SUPPLY_PROP_VOLTAGE_MAX,
	[USB_CURR_NOW]		= POWER_SUPPLY_PROP_CURRENT_NOW,
	[USB_CURR_MAX]		= POWER_SUPPLY_PROP_CURRENT_MAX,
	[USB_INPUT_CURR_LIMIT]	= POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT,
	[USB_ADAP_TYPE]		= POWER_SUPPLY_PROP_USB_TYPE,
	[USB_TEMP]		= POWER_SUPPLY_PROP_TEMP,
	[USB_SCOPE]		= POWER_SUPPLY_PROP_SCOPE,
};

static const int wls_prop_map[WLS_PROP_MAX] = {
	[WLS_ONLINE]		= POWER_SUPPLY_PROP_ONLINE,
	[WLS_VOLT_NOW]		= POWER_SUPPLY_PROP_VOLTAGE_NOW,
	[WLS_VOLT_MAX]		= POWER_SUPPLY_PROP_VOLTAGE_MAX,
	[WLS_CURR_NOW]		= POWER_SUPPLY_PROP_CURRENT_NOW,
	[WLS_CURR_MAX]		= POWER_SUPPLY_PROP_CURRENT_MAX,
	[WLS_TX_ADAPTER]	= POWER_SUPPLY_PROP_TX_ADAPTER,
};

static const int xm_prop_map[XM_PROP_MAX] = {

};

static const unsigned int bcdev_usb_extcon_cable[] = {
	EXTCON_USB,
	EXTCON_USB_HOST,
	EXTCON_NONE,
};

/* Standard usb_type definitions similar to power_supply_sysfs.c */
static const char * const power_supply_usb_type_text[] = {
	"Unknown", "USB", "USB_DCP", "USB_CDP", "USB_ACA", "USB_C",
	"USB_PD", "PD_DRP", "PD_PPS", "BrickID", "USB_HVDCP",
	"USB_HVDCP3","USB_HVDCP3P5", "USB_FLOAT"
};

static const char * const power_supply_usbc_text[] = {
	"Nothing attached",
	"Source attached (default current)",
	"Source attached (medium current)",
	"Source attached (high current)",
	"Non compliant",
	"Sink attached",
	"Powered cable w/ sink",
	"Debug Accessory",
	"Audio Adapter",
	"Powered cable w/o sink",
};

static struct battery_chg_dev *sbcdev;

static int StringToHex(char *str, unsigned char *out, unsigned int *outlen)
{
	char *p = str;
	char high = 0, low = 0;
	int tmplen = strlen(p), cnt = 0;
	tmplen = strlen(p);
	while(cnt < (tmplen / 2))
	{
		high = ((*p > '9') && ((*p <= 'F') || (*p <= 'f'))) ? *p - 48 - 7 : *p - 48;
		low = (*(++ p) > '9' && ((*p <= 'F') || (*p <= 'f'))) ? *(p) - 48 - 7 : *(p) - 48;
		out[cnt] = ((high & 0x0f) << 4 | (low & 0x0f));
		p ++;
		cnt ++;
	}
	if(tmplen % 2 != 0) out[cnt] = ((*p > '9') && ((*p <= 'F') || (*p <= 'f'))) ? *p - 48 - 7 : *p - 48;

	if(outlen != NULL) *outlen = tmplen / 2 + tmplen % 2;

	return tmplen / 2 + tmplen % 2;
}

/* Custom usb_type definitions */
static const char * const qc_power_supply_usb_type_text[] = {
	"HVDCP", "HVDCP_3", "HVDCP_3P5","USB_FLOAT","HVDCP_3"
};

static int battery_chg_fw_write(struct battery_chg_dev *bcdev, void *data,
				int len)
{
	int rc;

	if (atomic_read(&bcdev->state) == PMIC_GLINK_STATE_DOWN) {
		pr_debug("glink state is down\n");
		return -ENOTCONN;
	}

	reinit_completion(&bcdev->fw_buf_ack);
	rc = pmic_glink_write(bcdev->client, data, len);
	if (!rc) {
		rc = wait_for_completion_timeout(&bcdev->fw_buf_ack,
					msecs_to_jiffies(WLS_FW_WAIT_TIME_MS));
		if (!rc) {
			pr_err("Error, timed out sending message\n");
			return -ETIMEDOUT;
		}

		rc = 0;
	}

	return rc;
}

#define BSWAP_32(x) \
	(u32)((((u32)(x) & 0xff000000) >> 24) | \
			(((u32)(x) & 0x00ff0000) >> 8) | \
			(((u32)(x) & 0x0000ff00) << 8) | \
			(((u32)(x) & 0x000000ff) << 24))

static int battery_chg_request_property(void *data, int len, u32 *property,
					bool *has_property)
{
	struct pmic_glink_hdr *hdr = data;
	struct battery_charger_req_msg *req = data;

	if (len < (int)sizeof(*hdr))
		return -EINVAL;

	*has_property = false;
	switch (hdr->opcode) {
	case BC_BATTERY_STATUS_GET:
	case BC_BATTERY_STATUS_SET:
	case BC_USB_STATUS_GET:
	case BC_USB_STATUS_SET:
	case BC_WLS_STATUS_GET:
	case BC_WLS_STATUS_SET:
	case BC_XM_STATUS_GET:
	case BC_XM_STATUS_SET:
		*has_property = true;
		if (len == sizeof(*req)) {
			*property = req->property_id;
			return 0;
		}

		/* Xiaomi extension packets omit the standard battery_id. */
		if (((hdr->opcode == BC_WLS_STATUS_GET ||
		      hdr->opcode == BC_WLS_STATUS_SET) &&
		     len == sizeof(struct wls_fw_resp_msg)) ||
		    ((hdr->opcode == BC_XM_STATUS_GET ||
		      hdr->opcode == BC_XM_STATUS_SET) &&
		     (len == sizeof(struct xm_verify_digest_resp_msg) ||
		      len == sizeof(struct xm_ss_auth_resp_msg) ||
		      len == sizeof(struct xm_set_wls_bin_req_msg)))) {
			memcpy(property, (u8 *)data + sizeof(*hdr),
			       sizeof(*property));
			return 0;
		}
		return -EINVAL;
	default:
		/* Notify, shutdown and firmware requests have no property ID. */
		return 0;
	}
}

static int battery_chg_write(struct battery_chg_dev *bcdev, void *data,
				int len)
{
	struct pmic_glink_hdr *hdr = data;
	unsigned long flags;
	u32 property = 0;
	bool has_property;
	int rc;

	rc = battery_chg_request_property(data, len, &property, &has_property);
	if (rc)
		return rc;

	if (READ_ONCE(bcdev->removing))
		return -ENODEV;

	/*
	 * When the subsystem goes down, it's better to return the last
	 * known values until it comes back up. Hence, return 0 so that
	 * pmic_glink_write() is not attempted until pmic glink is up.
	 */
	if (atomic_read(&bcdev->state) == PMIC_GLINK_STATE_DOWN) {
		pr_debug("glink state is down\n");
		return 0;
	}

	if (bcdev->debug_battery_detected && bcdev->block_tx)
		return 0;

	mutex_lock(&bcdev->rw_lock);
	spin_lock_irqsave(&bcdev->ack_lock, flags);
	reinit_completion(&bcdev->ack);
	bcdev->pending_opcode = hdr->opcode;
	bcdev->pending_property = property;
	bcdev->pending_has_property = has_property;
	bcdev->resp_ret = 0;
	bcdev->request_pending = true;
	spin_unlock_irqrestore(&bcdev->ack_lock, flags);

	rc = pmic_glink_write(bcdev->client, data, len);
	if (!rc) {
		rc = wait_for_completion_timeout(&bcdev->ack,
					msecs_to_jiffies(BC_WAIT_TIME_MS));
		if (!rc) {
			pr_err("Error, timed out sending message\n");
			batt_res_note_err(bcdev, hdr->opcode,
					  has_property ? property : -1,
					  -ETIMEDOUT);
			rc = -ETIMEDOUT;
		} else {
			spin_lock_irqsave(&bcdev->ack_lock, flags);
			rc = bcdev->resp_ret;
			spin_unlock_irqrestore(&bcdev->ack_lock, flags);
		}
	}
	spin_lock_irqsave(&bcdev->ack_lock, flags);
	bcdev->request_pending = false;
	spin_unlock_irqrestore(&bcdev->ack_lock, flags);
	mutex_unlock(&bcdev->rw_lock);

	return rc;
}

static int write_ss_auth_prop_id(struct battery_chg_dev *bcdev,
			struct psy_state *pst, u32 prop_id, u32* buff)
{
	struct xm_ss_auth_resp_msg req_msg = { { 0 } };

	req_msg.property_id = prop_id;
	req_msg.hdr.owner = MSG_OWNER_BC;
	req_msg.hdr.type = MSG_TYPE_REQ_RESP;
	req_msg.hdr.opcode = pst->opcode_set;
	memcpy(req_msg.data, buff, BATTERY_SS_AUTH_DATA_LEN*sizeof(u32));

	pr_debug("psy: prop_id:%d size:%zu data[0]:0x%x data[1]:0x%x data[2]:0x%x data[3]:0x%x\n",
		req_msg.property_id, sizeof(req_msg), req_msg.data[0], req_msg.data[1], req_msg.data[2], req_msg.data[3]);

	return battery_chg_write(bcdev, &req_msg, sizeof(req_msg));
}

static int read_ss_auth_property_id(struct battery_chg_dev *bcdev,
			struct psy_state *pst, u32 prop_id)
{
	struct xm_ss_auth_resp_msg req_msg = { { 0 } };

	req_msg.property_id = prop_id;
	req_msg.hdr.owner = MSG_OWNER_BC;
	req_msg.hdr.type = MSG_TYPE_REQ_RESP;
	req_msg.hdr.opcode = pst->opcode_get;

	if (pst->psy)
		pr_debug("psy: %s prop_id: %u\n", pst->psy->desc->name,
			req_msg.property_id);

	return battery_chg_write(bcdev, &req_msg, sizeof(req_msg));
}

static int write_verify_digest_prop_id(struct battery_chg_dev *bcdev,
			struct psy_state *pst, u32 prop_id, u8* buff)
{
	struct xm_verify_digest_resp_msg req_msg = { { 0 } };

	req_msg.property_id = prop_id;
	req_msg.hdr.owner = MSG_OWNER_BC;
	req_msg.hdr.type = MSG_TYPE_REQ_RESP;
	req_msg.hdr.opcode = pst->opcode_set;
	req_msg.slave_fg = bcdev->slave_fg_verify_flag;
	memcpy(req_msg.digest, buff, BATTERY_DIGEST_LEN);

	pr_debug("psy: prop_id:%d size:%zu\n", req_msg.property_id, sizeof(req_msg));

	return battery_chg_write(bcdev, &req_msg, sizeof(req_msg));
}

static int read_verify_digest_property_id(struct battery_chg_dev *bcdev,
			struct psy_state *pst, u32 prop_id)
{
	struct xm_verify_digest_resp_msg req_msg = { { 0 } };

	req_msg.property_id = prop_id;
	req_msg.hdr.owner = MSG_OWNER_BC;
	req_msg.hdr.type = MSG_TYPE_REQ_RESP;
	req_msg.hdr.opcode = pst->opcode_get;
	req_msg.slave_fg = bcdev->slave_fg_verify_flag;

	if (pst->psy)
		pr_debug("psy: %s prop_id: %u\n", pst->psy->desc->name,
			req_msg.property_id);

	return battery_chg_write(bcdev, &req_msg, sizeof(req_msg));
}

#if defined(CONFIG_MI_WIRELESS)
static int write_wls_bin_prop_id(struct battery_chg_dev *bcdev, struct psy_state *pst,
			u32 prop_id, u16 total_length, u8 serial_number, u8 fw_area, u8* buff)
{
	struct xm_set_wls_bin_req_msg req_msg = { { 0 } };

	req_msg.property_id = prop_id;
	req_msg.hdr.owner = MSG_OWNER_BC;
	req_msg.hdr.type = MSG_TYPE_REQ_RESP;
	req_msg.hdr.opcode = pst->opcode_set;
	req_msg.total_length = total_length;
	req_msg.serial_number = serial_number;
	req_msg.fw_area = fw_area;
	if(serial_number < total_length/MAX_STR_LEN)
		memcpy(req_msg.wls_fw_bin, buff, MAX_STR_LEN);
	else if(serial_number == total_length/MAX_STR_LEN)
		memcpy(req_msg.wls_fw_bin, buff, total_length - serial_number*MAX_STR_LEN);

	pr_debug("psy: prop_id:%d size:%zu\n", req_msg.property_id, sizeof(req_msg));

	return battery_chg_write(bcdev, &req_msg, sizeof(req_msg));
}

static int show_wls_fw_property_id(struct battery_chg_dev *bcdev,
				struct psy_state *pst, u32 prop_id)
{
	struct wls_fw_resp_msg req_msg = { { 0 } };

	req_msg.property_id = prop_id;
	req_msg.hdr.owner = MSG_OWNER_BC;
	req_msg.hdr.type = MSG_TYPE_REQ_RESP;
	req_msg.hdr.opcode = pst->opcode_get;

	if (pst->psy)
		pr_debug("psy: %s prop_id: %u\n", pst->psy->desc->name,
			req_msg.property_id);

	return battery_chg_write(bcdev, &req_msg, sizeof(req_msg));
}

static int update_wls_fw_version(struct battery_chg_dev *bcdev,
				struct psy_state *pst, u32 prop_id, u32 val)
{
	struct wls_fw_resp_msg req_msg = { { 0 } };

	req_msg.property_id = prop_id;
	req_msg.value = val;
	req_msg.hdr.owner = MSG_OWNER_BC;
	req_msg.hdr.type = MSG_TYPE_REQ_RESP;
	req_msg.hdr.opcode = pst->opcode_set;

	if (pst->psy)
		pr_debug("psy: %s prop_id: %u val: %u\n", pst->psy->desc->name,
						req_msg.property_id, val);

	return battery_chg_write(bcdev, &req_msg, sizeof(req_msg));
}
#endif

static int write_property_id(struct battery_chg_dev *bcdev,
			struct psy_state *pst, u32 prop_id, u32 val)
{
	struct battery_charger_req_msg req_msg = { { 0 } };

	req_msg.property_id = prop_id;
	req_msg.battery_id = 0;
	req_msg.value = val;
	req_msg.hdr.owner = MSG_OWNER_BC;
	req_msg.hdr.type = MSG_TYPE_REQ_RESP;
	req_msg.hdr.opcode = pst->opcode_set;

	if (pst->psy)
		pr_debug("psy: %s prop_id: %u val: %u\n", pst->psy->desc->name,
			req_msg.property_id, val);

	return battery_chg_write(bcdev, &req_msg, sizeof(req_msg));
}

static int read_property_id(struct battery_chg_dev *bcdev,
			struct psy_state *pst, u32 prop_id)
{
	struct battery_charger_req_msg req_msg = { { 0 } };

	req_msg.property_id = prop_id;
	req_msg.battery_id = 0;
	req_msg.value = 0;
	req_msg.hdr.owner = MSG_OWNER_BC;
	req_msg.hdr.type = MSG_TYPE_REQ_RESP;
	req_msg.hdr.opcode = pst->opcode_get;

	if (pst->psy)
		pr_debug("psy: %s prop_id: %u\n", pst->psy->desc->name,
			req_msg.property_id);

	return battery_chg_write(bcdev, &req_msg, sizeof(req_msg));
}

static int get_property_id(struct psy_state *pst,
			enum power_supply_property prop)
{
	u32 i;

	for (i = 0; i < pst->prop_count; i++)
		if (pst->map[i] == prop)
			return i;

	if (pst->psy)
		pr_err("No property id for property %d in psy %s\n", prop,
			pst->psy->desc->name);

	return -ENOENT;
}

static void battery_chg_notify_disable(struct battery_chg_dev *bcdev)
{
	struct battery_charger_set_notify_msg req_msg = { { 0 } };
	int rc;

	if (bcdev->notify_en) {
		/* Send request to disable notification */
		req_msg.hdr.owner = MSG_OWNER_BC;
		req_msg.hdr.type = MSG_TYPE_NOTIFY;
		req_msg.hdr.opcode = BC_DISABLE_NOTIFY_REQ;

		rc = battery_chg_write(bcdev, &req_msg, sizeof(req_msg));
		if (rc < 0)
			pr_err("Failed to disable notification rc=%d\n", rc);
		else
			bcdev->notify_en = false;
	}
}

static void battery_chg_notify_enable(struct battery_chg_dev *bcdev)
{
	struct battery_charger_set_notify_msg req_msg = { { 0 } };
	int rc;

	if (!bcdev->notify_en) {
		/* Send request to enable notification */
		req_msg.hdr.owner = MSG_OWNER_BC;
		req_msg.hdr.type = MSG_TYPE_NOTIFY;
		req_msg.hdr.opcode = BC_SET_NOTIFY_REQ;

		rc = battery_chg_write(bcdev, &req_msg, sizeof(req_msg));
		if (rc < 0)
			pr_err("Failed to enable notification rc=%d\n", rc);
		else
			bcdev->notify_en = true;
	}
}

static void battery_chg_state_cb(void *priv, enum pmic_glink_state state)
{
	struct battery_chg_dev *bcdev = priv;
	unsigned long flags;

	pr_debug("state: %d\n", state);

	if (READ_ONCE(bcdev->removing))
		return;

	atomic_set(&bcdev->state, state);
	if (state == PMIC_GLINK_STATE_UP) {
		schedule_work(&bcdev->subsys_up_work);
	} else if (state == PMIC_GLINK_STATE_DOWN) {
		bcdev->applied_thermal_level = -EINVAL;
		bcdev->notify_en = false;
		spin_lock_irqsave(&bcdev->ack_lock, flags);
		if (bcdev->request_pending) {
			bcdev->resp_ret = -ENOTCONN;
			bcdev->request_pending = false;
			complete(&bcdev->ack);
		}
		spin_unlock_irqrestore(&bcdev->ack_lock, flags);
	}
}

/**
 * qti_battery_charger_get_prop() - Gets the property being requested
 *
 * @name: Power supply name
 * @prop_id: Property id to be read
 * @val: Pointer to value that needs to be updated
 *
 * Return: 0 if success, negative on error.
 */
int qti_battery_charger_get_prop(const char *name,
				enum battery_charger_prop prop_id, int *val)
{
	struct power_supply *psy;
	struct battery_chg_dev *bcdev;
	struct psy_state *pst;
	int rc = 0;

	if (prop_id >= BATTERY_CHARGER_PROP_MAX)
		return -EINVAL;

	if (strcmp(name, "battery") && strcmp(name, "usb") &&
	    strcmp(name, "wireless"))
		return -EINVAL;

	psy = power_supply_get_by_name(name);
	if (!psy)
		return -ENODEV;

	bcdev = power_supply_get_drvdata(psy);
	if (!bcdev) {
		power_supply_put(psy);
		return -ENODEV;
	}

	switch (prop_id) {
	case BATTERY_RESISTANCE:
		pst = &bcdev->psy_list[PSY_TYPE_BATTERY];
		rc = read_property_id(bcdev, pst, BATT_RESISTANCE);
		if (!rc)
			*val = pst->prop[BATT_RESISTANCE];
		break;
	default:
		break;
	}

	power_supply_put(psy);

	return rc;
}
EXPORT_SYMBOL(qti_battery_charger_get_prop);

static bool validate_message(struct battery_charger_resp_msg *resp_msg,
				size_t len)
{
	struct xm_verify_digest_resp_msg *verify_digest_resp_msg = (struct xm_verify_digest_resp_msg *)resp_msg;
	struct xm_ss_auth_resp_msg *ss_auth_resp_msg = (struct xm_ss_auth_resp_msg *)resp_msg;

	if (len == sizeof(*verify_digest_resp_msg) || len == sizeof(*ss_auth_resp_msg)) {
		return true;
	}

	if (len != sizeof(*resp_msg)) {
		pr_err("Incorrect response length %zu for opcode %#x\n", len,
			resp_msg->hdr.opcode);
		return false;
	}

	if (resp_msg->ret_code) {
		pr_err("Error in response for opcode %#x prop_id %u, rc=%d\n",
			resp_msg->hdr.opcode, resp_msg->property_id,
			(int)resp_msg->ret_code);
		return false;
	}

	return true;
}

static void battery_chg_ack_resp_error(struct battery_chg_dev *bcdev,
				       struct battery_charger_resp_msg *resp_msg,
				       size_t len, bool *ack_set)
{
	if (len == sizeof(*resp_msg) && resp_msg->ret_code) {
		bcdev->resp_ret = (int)resp_msg->ret_code < 0 ?
				  (int)resp_msg->ret_code : -EINVAL;
		*ack_set = true;
		batt_res_note_err(bcdev, resp_msg->hdr.opcode,
				  resp_msg->property_id,
				  (int)resp_msg->ret_code);
	}
}

static struct power_supply_desc usb_psy_desc;

#define MODEL_DEBUG_BOARD	"Debug_Board"
static void handle_message(struct battery_chg_dev *bcdev, void *data,
				size_t len)
{
	struct battery_charger_resp_msg *resp_msg = data;
	struct battery_model_resp_msg *model_resp_msg = data;
	struct xm_verify_digest_resp_msg *verify_digest_resp_msg = data;
	struct xm_ss_auth_resp_msg *ss_auth_resp_msg = data;
	struct wls_fw_resp_msg *wls_fw_ver_resp_msg = data;
	struct wireless_fw_check_resp *fw_check_msg;
	struct wireless_fw_push_buf_resp *fw_resp_msg;
	struct wireless_fw_update_status *fw_update_msg;
	struct wireless_fw_get_version_resp *fw_ver_msg;
	struct psy_state *pst;
	unsigned long flags = 0;
	bool async_fw;
	bool ack_set = false;

	if (len < sizeof(resp_msg->hdr))
		return;

	async_fw = resp_msg->hdr.opcode == BC_WLS_FW_PUSH_BUF_RESP ||
		   resp_msg->hdr.opcode == BC_WLS_FW_UPDATE_STATUS_RESP;
	if (!async_fw) {
		spin_lock_irqsave(&bcdev->ack_lock, flags);
		if (!bcdev->request_pending ||
		    resp_msg->hdr.opcode != bcdev->pending_opcode)
			goto unlock;
		if (bcdev->pending_has_property &&
		    (len < sizeof(resp_msg->hdr) + sizeof(resp_msg->property_id) ||
		     resp_msg->property_id != bcdev->pending_property))
			goto unlock;
	}

	switch (resp_msg->hdr.opcode) {
	case BC_BATTERY_STATUS_GET:
		pst = &bcdev->psy_list[PSY_TYPE_BATTERY];

		/* Handle model response uniquely as it's a string */
		if (pst->model && len == sizeof(*model_resp_msg)) {
			memcpy(pst->model, model_resp_msg->model, MAX_STR_LEN);
			pst->model[MAX_STR_LEN - 1] = '\0';
			ack_set = true;
			bcdev->debug_battery_detected = !strcmp(pst->model,
					MODEL_DEBUG_BOARD);
			break;
		}

		/* Other response should be of same type as they've u32 value */
		if (validate_message(resp_msg, len) &&
		    resp_msg->property_id < pst->prop_count) {
			pst->prop[resp_msg->property_id] = resp_msg->value;
			ack_set = true;
		} else {
			battery_chg_ack_resp_error(bcdev, resp_msg, len,
						   &ack_set);
		}

		break;
	case BC_USB_STATUS_GET:
		pst = &bcdev->psy_list[PSY_TYPE_USB];
		if (validate_message(resp_msg, len) &&
		    resp_msg->property_id < pst->prop_count) {
			pst->prop[resp_msg->property_id] = resp_msg->value;
			if (resp_msg->property_id == USB_ADAP_TYPE) {
				switch (resp_msg->value) {
					case ADAP_TYPE_DCP:
						usb_psy_desc.type = POWER_SUPPLY_TYPE_USB_DCP;
						break;
					case ADAP_TYPE_CDP:
						usb_psy_desc.type = POWER_SUPPLY_TYPE_USB_CDP;
						break;
					case ADAP_TYPE_PD:
						usb_psy_desc.type = POWER_SUPPLY_TYPE_USB_PD;
						break;
					case ADAP_TYPE_SDP:
						usb_psy_desc.type = POWER_SUPPLY_TYPE_USB;
						break;
					default:
						break;
				}
			}
			ack_set = true;
		} else {
			battery_chg_ack_resp_error(bcdev, resp_msg, len,
						   &ack_set);
		}

		break;
	case BC_WLS_STATUS_GET:
		pst = &bcdev->psy_list[PSY_TYPE_WLS];

		/* Handle model response uniquely as it's a string */
		if (pst->version && len == sizeof(*wls_fw_ver_resp_msg)) {
			memcpy(pst->version, wls_fw_ver_resp_msg->version, MAX_STR_LEN);
			pst->version[MAX_STR_LEN - 1] = '\0';
			ack_set = true;
			break;
		}

		if (validate_message(resp_msg, len) &&
		    resp_msg->property_id < pst->prop_count) {
			pst->prop[resp_msg->property_id] = resp_msg->value;
			ack_set = true;
		} else {
			battery_chg_ack_resp_error(bcdev, resp_msg, len,
						   &ack_set);
		}

		break;
	case BC_XM_STATUS_GET:
		pst = &bcdev->psy_list[PSY_TYPE_XM];

		/* Handle digest response uniquely as it's a string */
		if (bcdev->digest && len == sizeof(*verify_digest_resp_msg)) {
			memcpy(bcdev->digest, verify_digest_resp_msg->digest, BATTERY_DIGEST_LEN);
			ack_set = true;
			break;
		}
		if (bcdev->ss_auth_data && len == sizeof(*ss_auth_resp_msg)) {
			memcpy(bcdev->ss_auth_data, ss_auth_resp_msg->data, BATTERY_SS_AUTH_DATA_LEN*sizeof(u32));
			ack_set = true;
			break;
		}
		if (validate_message(resp_msg, len) &&
			resp_msg->property_id < pst->prop_count) {
			pst->prop[resp_msg->property_id] = resp_msg->value;
			ack_set = true;
		} else {
			battery_chg_ack_resp_error(bcdev, resp_msg, len,
						   &ack_set);
		}

		break;
	case BC_BATTERY_STATUS_SET:
	case BC_USB_STATUS_SET:
	case BC_WLS_STATUS_SET:
	case BC_XM_STATUS_SET:
		if (validate_message(data, len))
			ack_set = true;
		else
			battery_chg_ack_resp_error(bcdev, resp_msg, len,
						   &ack_set);

		break;
	case BC_SET_NOTIFY_REQ:
	case BC_DISABLE_NOTIFY_REQ:
	case BC_SHUTDOWN_NOTIFY:
	case BC_SHIP_MODE_REQ_SET:
		/* Always ACK response for notify or ship_mode request */
		ack_set = true;
		break;
	case BC_WLS_FW_CHECK_UPDATE:
		if (len == sizeof(*fw_check_msg)) {
			fw_check_msg = data;
			if (fw_check_msg->ret_code == 1)
				bcdev->wls_fw_update_reqd = true;
			ack_set = true;
		} else {
			pr_err("Incorrect response length %zu for wls_fw_check_update\n",
				len);
		}
		break;
	case BC_WLS_FW_PUSH_BUF_RESP:
		if (len == sizeof(*fw_resp_msg)) {
			fw_resp_msg = data;
			if (fw_resp_msg->fw_update_status == 1)
				complete(&bcdev->fw_buf_ack);
		} else {
			pr_err("Incorrect response length %zu for wls_fw_push_buf_resp\n",
				len);
		}
		break;
	case BC_WLS_FW_UPDATE_STATUS_RESP:
		if (len == sizeof(*fw_update_msg)) {
			fw_update_msg = data;
			if (fw_update_msg->fw_update_done == 1)
				complete(&bcdev->fw_update_ack);
			else
				pr_err("Wireless FW update not done %d\n",
					(int)fw_update_msg->fw_update_done);
		} else {
			pr_err("Incorrect response length %zu for wls_fw_update_status_resp\n",
				len);
		}
		break;
	case BC_WLS_FW_GET_VERSION:
		if (len == sizeof(*fw_ver_msg)) {
			fw_ver_msg = data;
			bcdev->wls_fw_version = fw_ver_msg->fw_version;
			ack_set = true;
		} else {
			pr_err("Incorrect response length %zu for wls_fw_get_version\n",
				len);
		}
		break;
	default:
		pr_err("Unknown opcode: %u\n", resp_msg->hdr.opcode);
		break;
	}

	if (ack_set) {
		bcdev->request_pending = false;
		complete(&bcdev->ack);
	}
unlock:
	if (!async_fw)
		spin_unlock_irqrestore(&bcdev->ack_lock, flags);
}

static void battery_chg_update_uusb_type(struct battery_chg_dev *bcdev,
					 u32 adap_type)
{
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_USB];
	int rc;

	/* Handle the extcon notification for uUSB case only */
	if (bcdev->connector_type != USB_CONNECTOR_TYPE_MICRO_USB)
		return;

	rc = read_property_id(bcdev, pst, USB_SCOPE);
	if (rc < 0) {
		pr_err("Failed to read USB_SCOPE rc=%d\n", rc);
		return;
	}

	switch (pst->prop[USB_SCOPE]) {
	case POWER_SUPPLY_SCOPE_DEVICE:
		if (adap_type == POWER_SUPPLY_USB_TYPE_SDP ||
		    adap_type == POWER_SUPPLY_USB_TYPE_CDP) {
			/* Device mode connect notification */
			extcon_set_state_sync(bcdev->extcon, EXTCON_USB, 1);
			bcdev->usb_prev_mode = EXTCON_USB;
			rc = qti_typec_partner_register(bcdev->typec_class,
							TYPEC_DEVICE);
			if (rc < 0)
				pr_err("Failed to register typec partner rc=%d\n",
					rc);
		}
		break;
	case POWER_SUPPLY_SCOPE_SYSTEM:
		/* Host mode connect notification */
		extcon_set_state_sync(bcdev->extcon, EXTCON_USB_HOST, 1);
		bcdev->usb_prev_mode = EXTCON_USB_HOST;
		rc = qti_typec_partner_register(bcdev->typec_class, TYPEC_HOST);
		if (rc < 0)
			pr_err("Failed to register typec partner rc=%d\n",
				rc);
		break;
	default:
		if (bcdev->usb_prev_mode == EXTCON_USB ||
		    bcdev->usb_prev_mode == EXTCON_USB_HOST) {
			/* Disconnect notification */
			extcon_set_state_sync(bcdev->extcon,
					      bcdev->usb_prev_mode, 0);
			bcdev->usb_prev_mode = EXTCON_NONE;
			qti_typec_partner_unregister(bcdev->typec_class);
		}
		break;
	}
}

static void battery_chg_update_usb_type_work(struct work_struct *work)
{
	struct battery_chg_dev *bcdev = container_of(work,
					struct battery_chg_dev, usb_type_work);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_USB];
	int rc;

	rc = read_property_id(bcdev, pst, USB_ADAP_TYPE);
	if (rc < 0) {
		pr_err("Failed to read USB_ADAP_TYPE rc=%d\n", rc);
		return;
	}

	/* Reset usb_icl_ua whenever USB adapter type changes */
	if (pst->prop[USB_ADAP_TYPE] != POWER_SUPPLY_USB_TYPE_SDP &&
	    pst->prop[USB_ADAP_TYPE] != POWER_SUPPLY_USB_TYPE_PD)
		bcdev->usb_icl_ua = 0;

	pr_debug("usb_adap_type: %u\n", pst->prop[USB_ADAP_TYPE]);

	switch (pst->prop[USB_ADAP_TYPE]) {
	case POWER_SUPPLY_USB_TYPE_SDP:
		usb_psy_desc.type = POWER_SUPPLY_TYPE_USB;
		break;
	case POWER_SUPPLY_USB_TYPE_DCP:
	case POWER_SUPPLY_USB_TYPE_APPLE_BRICK_ID:
	case QTI_POWER_SUPPLY_USB_TYPE_HVDCP:
	case QTI_POWER_SUPPLY_USB_TYPE_HVDCP_3:
	case QTI_POWER_SUPPLY_USB_TYPE_HVDCP_3P5:
	case QTI_POWER_SUPPLY_USB_TYPE_HVDCP_3_CLASSB:
		usb_psy_desc.type = POWER_SUPPLY_TYPE_USB_DCP;
		break;
	case POWER_SUPPLY_USB_TYPE_CDP:
		usb_psy_desc.type = POWER_SUPPLY_TYPE_USB_CDP;
		break;
	case POWER_SUPPLY_USB_TYPE_ACA:
		usb_psy_desc.type = POWER_SUPPLY_TYPE_USB_ACA;
		break;
	case POWER_SUPPLY_USB_TYPE_C:
		usb_psy_desc.type = POWER_SUPPLY_TYPE_USB_TYPE_C;
		break;
	case POWER_SUPPLY_USB_TYPE_PD:
	case POWER_SUPPLY_USB_TYPE_PD_DRP:
	case POWER_SUPPLY_USB_TYPE_PD_PPS:
		usb_psy_desc.type = POWER_SUPPLY_TYPE_USB_PD;
		break;
	default:
		//usb_psy_desc.type = POWER_SUPPLY_TYPE_USB;
		usb_psy_desc.type = POWER_SUPPLY_TYPE_UNKNOWN;
		break;
	}

	battery_chg_update_uusb_type(bcdev, pst->prop[USB_ADAP_TYPE]);
}

static void battery_chg_fb_notifier_work(struct work_struct *work)
{
	struct battery_chg_dev *bcdev = container_of(work,
					struct battery_chg_dev, fb_notifier_work);
	int rc;

	rc = write_property_id(bcdev, &bcdev->psy_list[PSY_TYPE_XM],
			XM_PROP_FB_BLANK_STATE, READ_ONCE(bcdev->blank_state));
	if (rc < 0)
		pr_debug("Failed to write XM_PROP_FB_BLANK_STATE, rc=%d\n", rc);
}

static void handle_notification(struct battery_chg_dev *bcdev, void *data,
				size_t len)
{
	struct battery_charger_notify_msg *notify_msg = data;
	struct psy_state *pst = NULL;

	if (len != sizeof(*notify_msg)) {
		pr_err("Incorrect response length %zu\n", len);
		return;
	}

	pr_err("notification: %#x\n", notify_msg->notification);

	switch (notify_msg->notification) {
	case BC_BATTERY_STATUS_GET:
	case BC_GENERIC_NOTIFY:
		pst = &bcdev->psy_list[PSY_TYPE_BATTERY];
		break;
	case BC_USB_STATUS_GET:
		pst = &bcdev->psy_list[PSY_TYPE_USB];
		schedule_work(&bcdev->usb_type_work);
		break;
	case BC_WLS_STATUS_GET:
		pst = &bcdev->psy_list[PSY_TYPE_WLS];
		break;
	case BC_XM_STATUS_GET:
		schedule_delayed_work(&bcdev->xm_prop_change_work, 0);
		break;
	default:
		break;
	}

	if (pst && pst->psy) {
		/*
		 * For charger mode, keep the device awake at least for 50 ms
		 * so that device won't enter suspend when a non-SDP charger
		 * is removed. This would allow the userspace process like
		 * "charger" to be able to read power supply uevents to take
		 * appropriate actions (e.g. shutting down when the charger is
		 * unplugged).
		 */
		power_supply_changed(pst->psy);
		if (!bcdev->reverse_chg_flag)
			pm_wakeup_dev_event(bcdev->dev, 50, true);
	}
}

#ifdef CONFIG_QTI_BATTERY_TAOYAO_STOCK
/* Stock XM status packets of this size carry an unsolicited ADSP report. */
struct taoyao_dfx_report {
	struct pmic_glink_hdr hdr;
	u32 property_id;
	u32 event;
	u32 data[5];
};

static void taoyao_handle_dfx_report(struct battery_chg_dev *bcdev,
				     const struct taoyao_dfx_report *report)
{
	u8 event = report->event;

	BUILD_BUG_ON(sizeof(struct taoyao_dfx_report) != 40);
	BUILD_BUG_ON(offsetof(struct taoyao_dfx_report, event) != 16);
	BUILD_BUG_ON(offsetof(struct taoyao_dfx_report, data) != 20);

	if (!event || event > 40) {
		dev_warn_ratelimited(bcdev->dev,
			"Unknown ADSP charger report %u\n", event);
		return;
	}
	taoyao_miev_dfx_report(event, report->data[0], report->data[1]);
}
#endif

static int battery_chg_callback(void *priv, void *data, size_t len)
{
	struct pmic_glink_hdr *hdr = data;
	struct battery_chg_dev *bcdev = priv;

	if (len < sizeof(*hdr))
		return -EINVAL;

	pr_debug("owner: %u type: %u opcode: %#x len: %zu\n", hdr->owner,
		hdr->type, hdr->opcode, len);

	if (!READ_ONCE(bcdev->initialized) || READ_ONCE(bcdev->removing)) {
		pr_debug("Driver initialization failed or removing: Dropping glink callback message: state %d\n",
			 atomic_read(&bcdev->state));
		return 0;
	}

#ifdef CONFIG_QTI_BATTERY_TAOYAO_STOCK
	if (hdr->opcode == BC_XM_STATUS_GET &&
	    len == sizeof(struct taoyao_dfx_report)) {
		taoyao_handle_dfx_report(bcdev, data);
		return 0;
	}
#endif
	if (hdr->opcode == BC_NOTIFY_IND)
		handle_notification(bcdev, data, len);
	else
		handle_message(bcdev, data, len);

	return 0;
}

static int wls_psy_get_prop(struct power_supply *psy,
		enum power_supply_property prop,
		union power_supply_propval *pval)
{
	struct battery_chg_dev *bcdev = power_supply_get_drvdata(psy);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_WLS];
	int prop_id, rc;

	pval->intval = -ENODATA;

	prop_id = get_property_id(pst, prop);
	if (prop_id < 0)
		return prop_id;

	rc = read_property_id(bcdev, pst, prop_id);
	if (rc < 0)
		return rc;

	pval->intval = pst->prop[prop_id];

	return 0;
}

static int wls_psy_set_prop(struct power_supply *psy,
		enum power_supply_property prop,
		const union power_supply_propval *pval)
{
	return 0;
}

static int wls_psy_prop_is_writeable(struct power_supply *psy,
		enum power_supply_property prop)
{
	return 0;
}

static enum power_supply_property wls_props[] = {
	POWER_SUPPLY_PROP_ONLINE,
	POWER_SUPPLY_PROP_VOLTAGE_NOW,
	POWER_SUPPLY_PROP_VOLTAGE_MAX,
	POWER_SUPPLY_PROP_CURRENT_NOW,
	POWER_SUPPLY_PROP_CURRENT_MAX,
#if defined(CONFIG_MI_WIRELESS)
	POWER_SUPPLY_PROP_TX_ADAPTER,
#endif
};

static const struct power_supply_desc wls_psy_desc = {
	.name			= "wireless",
	.type			= POWER_SUPPLY_TYPE_WIRELESS,
	.properties		= wls_props,
	.num_properties		= ARRAY_SIZE(wls_props),
	.get_property		= wls_psy_get_prop,
	.set_property		= wls_psy_set_prop,
	.property_is_writeable	= wls_psy_prop_is_writeable,
};

static const char *get_usb_type_name(u32 usb_type)
{
	u32 i;

	if (usb_type >= QTI_POWER_SUPPLY_USB_TYPE_HVDCP &&
	    usb_type <= QTI_POWER_SUPPLY_USB_TYPE_HVDCP_3_CLASSB) {
		for (i = 0; i < ARRAY_SIZE(qc_power_supply_usb_type_text);
		     i++) {
			if (i == (usb_type - QTI_POWER_SUPPLY_USB_TYPE_HVDCP))
				return qc_power_supply_usb_type_text[i];
		}
		return "Unknown";
	}

	for (i = 0; i < ARRAY_SIZE(power_supply_usb_type_text); i++) {
		if (i == usb_type)
			return power_supply_usb_type_text[i];
	}

	return "Unknown";
}

static int usb_psy_set_icl(struct battery_chg_dev *bcdev, u32 prop_id, int val)
{
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_USB];
	u32 temp;
	int rc;

	rc = read_property_id(bcdev, pst, USB_ADAP_TYPE);
	if (rc < 0) {
		pr_err("Failed to read prop USB_ADAP_TYPE, rc=%d\n", rc);
		return rc;
	}

	/* Allow this only for SDP or USB_PD and not for other charger types */
	if (pst->prop[USB_ADAP_TYPE] != POWER_SUPPLY_USB_TYPE_SDP &&
	    pst->prop[USB_ADAP_TYPE] != POWER_SUPPLY_USB_TYPE_PD)
		return -EINVAL;

	/*
	 * Input current limit (ICL) can be set by different clients. E.g. USB
	 * driver can request for a current of 500/900 mA depending on the
	 * port type. Also, clients like EUD driver can pass 0 or -22 to
	 * suspend or unsuspend the input for its use case.
	 */

	temp = val;
	if (val < 0)
		temp = UINT_MAX;

	rc = write_property_id(bcdev, pst, prop_id, temp);
	if (rc < 0) {
		pr_err("Failed to set ICL (%u uA) rc=%d\n", temp, rc);
	} else {
		pr_debug("Set ICL to %u\n", temp);
		bcdev->usb_icl_ua = temp;
	}

	return rc;
}

typedef enum {
  POWER_SUPPLY_USB_REAL_TYPE_HVDCP2=0x80,
  POWER_SUPPLY_USB_REAL_TYPE_HVDCP3=0x81,
  POWER_SUPPLY_USB_REAL_TYPE_HVDCP3P5=0x82,
  POWER_SUPPLY_USB_REAL_TYPE_USB_FLOAT=0x83,
  POWER_SUPPLY_USB_REAL_TYPE_HVDCP3_CLASSB=0x84,
}power_supply_usb_type;

struct quick_charge {
	int adap_type;
	enum power_supply_quick_charge_type adap_cap;
};

struct quick_charge adapter_cap[11] = {
	{ POWER_SUPPLY_USB_TYPE_SDP,        QUICK_CHARGE_NORMAL },
	{ POWER_SUPPLY_USB_TYPE_DCP,    QUICK_CHARGE_NORMAL },
	{ POWER_SUPPLY_USB_TYPE_CDP,    QUICK_CHARGE_NORMAL },
	{ POWER_SUPPLY_USB_TYPE_ACA,    QUICK_CHARGE_NORMAL },
	{ POWER_SUPPLY_USB_REAL_TYPE_USB_FLOAT,  QUICK_CHARGE_NORMAL },
	{ POWER_SUPPLY_USB_TYPE_PD,       QUICK_CHARGE_FAST },
	{ POWER_SUPPLY_USB_REAL_TYPE_HVDCP2,    QUICK_CHARGE_FAST },
	{ POWER_SUPPLY_USB_REAL_TYPE_HVDCP3,  QUICK_CHARGE_FAST },
	{ POWER_SUPPLY_USB_REAL_TYPE_HVDCP3_CLASSB,  QUICK_CHARGE_FLASH },
	{ POWER_SUPPLY_USB_REAL_TYPE_HVDCP3P5,  QUICK_CHARGE_FLASH },
	{0, 0},
};
#define ADAPTER_NONE              0x0
#define ADAPTER_XIAOMI_QC3_20W    0x9
#define ADAPTER_XIAOMI_PD_20W     0xa
#define ADAPTER_XIAOMI_CAR_20W    0xb
#define ADAPTER_XIAOMI_PD_30W     0xc
#define ADAPTER_VOICE_BOX_30W     0xd
#define ADAPTER_XIAOMI_PD_50W     0xe
#define ADAPTER_XIAOMI_PD_60W     0xf
#define ADAPTER_XIAOMI_PD_100W    0x10
static int get_quick_charge_type(struct battery_chg_dev *bcdev)
{
	int i = 0,verify_digiest = 0;
	int rc;
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_BATTERY];
	enum power_supply_usb_type		real_charger_type = 0;
	int		batt_health;
	u32 apdo_max;
#if defined(CONFIG_MI_WIRELESS)
	u32 tx_adapter = 0;
#endif
	rc = read_property_id(bcdev, pst, BATT_HEALTH);
	if (rc < 0)
		return rc;
	batt_health = pst->prop[BATT_HEALTH];

	pst = &bcdev->psy_list[PSY_TYPE_USB];
	rc = read_property_id(bcdev, pst, USB_REAL_TYPE);
	if (rc < 0)
		return rc;
	real_charger_type = pst->prop[USB_REAL_TYPE];
	pst = &bcdev->psy_list[PSY_TYPE_XM];
	rc = read_property_id(bcdev, pst, XM_PROP_PD_VERIFED);
	if (rc < 0)
		return rc;
	verify_digiest = pst->prop[XM_PROP_PD_VERIFED];

	rc = read_property_id(bcdev, pst, XM_PROP_APDO_MAX);
	if (rc < 0)
		return rc;
	apdo_max =  pst->prop[XM_PROP_APDO_MAX];

#if defined(CONFIG_MI_WIRELESS)
	rc = read_property_id(bcdev, pst, XM_PROP_TX_ADAPTER);
	if (rc < 0)
		return rc;
	tx_adapter = pst->prop[XM_PROP_TX_ADAPTER];
#endif

	if ((batt_health == POWER_SUPPLY_HEALTH_COLD) ||(batt_health == POWER_SUPPLY_HEALTH_WARM) 
	      || (batt_health == POWER_SUPPLY_HEALTH_OVERHEAT) || (batt_health == POWER_SUPPLY_HEALTH_OVERVOLTAGE))
		return QUICK_CHARGE_NORMAL;

	if (real_charger_type == POWER_SUPPLY_USB_TYPE_PD_PPS && verify_digiest == 1) {
		if (apdo_max >= 50)
			return QUICK_CHARGE_SUPER;
		else
			return QUICK_CHARGE_TURBE;
	}
	else if(real_charger_type == POWER_SUPPLY_USB_TYPE_PD_PPS)
		return QUICK_CHARGE_FAST;

#if defined(CONFIG_MI_WIRELESS)
	switch(tx_adapter)
	{
		case ADAPTER_NONE:
			break;
		case ADAPTER_XIAOMI_QC3_20W:
		case ADAPTER_XIAOMI_PD_20W:
		case ADAPTER_XIAOMI_CAR_20W:
		case ADAPTER_XIAOMI_PD_30W:
		case ADAPTER_VOICE_BOX_30W:
			return QUICK_CHARGE_TURBE;
		case ADAPTER_XIAOMI_PD_50W:
		case ADAPTER_XIAOMI_PD_60W:
		case ADAPTER_XIAOMI_PD_100W:
			return QUICK_CHARGE_SUPER;
		default:
			return QUICK_CHARGE_NORMAL;
	}
#endif

	while (adapter_cap[i].adap_type != 0) {
		if (real_charger_type == adapter_cap[i].adap_type) {
			return adapter_cap[i].adap_cap;
		}
		i++;
	}

	return QUICK_CHARGE_NORMAL;
}

static int battery_psy_set_fcc(struct battery_chg_dev *bcdev, u32 prop_id, int val)
{
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_BATTERY];
	u32 temp;
	int rc;

	temp = val;
	if (val < 0)
		temp = UINT_MAX;

	rc = write_property_id(bcdev, pst, prop_id, temp);
	if (!rc)
		pr_debug("Set FCC to %u\n", temp);

	return rc;
}

static int usb_psy_get_prop(struct power_supply *psy,
		enum power_supply_property prop,
		union power_supply_propval *pval)
{
	struct battery_chg_dev *bcdev = power_supply_get_drvdata(psy);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_USB];
	int prop_id, rc;

	pval->intval = -ENODATA;
	if (prop == POWER_SUPPLY_PROP_QUICK_CHARGE_TYPE)
	{
		rc = get_quick_charge_type(bcdev);
		if (rc < 0)
			return rc;
		pval->intval = rc;
		return 0;
	}

	prop_id = get_property_id(pst, prop);
	if (prop_id < 0)
		return prop_id;

	rc = read_property_id(bcdev, pst, prop_id);
	if (rc < 0)
		return rc;

	pval->intval = pst->prop[prop_id];
	if (prop == POWER_SUPPLY_PROP_TEMP)
		pval->intval = DIV_ROUND_CLOSEST((int)pval->intval, 10);

	return 0;
}

static int usb_psy_set_prop(struct power_supply *psy,
		enum power_supply_property prop,
		const union power_supply_propval *pval)
{
	struct battery_chg_dev *bcdev = power_supply_get_drvdata(psy);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_USB];
	int prop_id, rc = 0;

	prop_id = get_property_id(pst, prop);
	if (prop_id < 0)
		return prop_id;

	switch (prop) {
	case POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT:
		rc = usb_psy_set_icl(bcdev, prop_id, pval->intval);
		break;
	default:
		break;
	}

	return rc;
}

static int usb_psy_prop_is_writeable(struct power_supply *psy,
		enum power_supply_property prop)
{
	switch (prop) {
	case POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT:
		return 1;
	default:
		break;
	}

	return 0;
}

static enum power_supply_property usb_props[] = {
	POWER_SUPPLY_PROP_ONLINE,
	POWER_SUPPLY_PROP_VOLTAGE_NOW,
	POWER_SUPPLY_PROP_VOLTAGE_MAX,
	POWER_SUPPLY_PROP_CURRENT_NOW,
	POWER_SUPPLY_PROP_CURRENT_MAX,
	POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT,
	POWER_SUPPLY_PROP_USB_TYPE,
	POWER_SUPPLY_PROP_TEMP,
	POWER_SUPPLY_PROP_QUICK_CHARGE_TYPE,
	POWER_SUPPLY_PROP_SCOPE,
};

static enum power_supply_usb_type usb_psy_supported_types[] = {
	POWER_SUPPLY_USB_TYPE_UNKNOWN,
	POWER_SUPPLY_USB_TYPE_SDP,
	POWER_SUPPLY_USB_TYPE_DCP,
	POWER_SUPPLY_USB_TYPE_CDP,
	POWER_SUPPLY_USB_TYPE_ACA,
	POWER_SUPPLY_USB_TYPE_C,
	POWER_SUPPLY_USB_TYPE_PD,
	POWER_SUPPLY_USB_TYPE_PD_DRP,
	POWER_SUPPLY_USB_TYPE_PD_PPS,
	POWER_SUPPLY_USB_TYPE_APPLE_BRICK_ID,
};

static struct power_supply_desc usb_psy_desc = {
	.name			= "usb",
	.type			= POWER_SUPPLY_TYPE_USB,
	.properties		= usb_props,
	.num_properties		= ARRAY_SIZE(usb_props),
	.get_property		= usb_psy_get_prop,
	.set_property		= usb_psy_set_prop,
	.usb_types		= usb_psy_supported_types,
	.num_usb_types		= ARRAY_SIZE(usb_psy_supported_types),
	.property_is_writeable	= usb_psy_prop_is_writeable,
};

static int battery_chg_apply_thermal_level(struct battery_chg_dev *bcdev,
					   int val, bool force)
{
	int rc, hw_val = val;

	if (!bcdev->num_thermal_levels)
		return 0;

	if (bcdev->num_thermal_levels < 0) {
		pr_err("Incorrect num_thermal_levels\n");
		return -EINVAL;
	}

	if (val < 0 || val >= bcdev->num_thermal_levels)
		return -EINVAL;

#ifndef CONFIG_QTI_BATTERY_TAOYAO_STOCK
	if (!force && val == bcdev->curr_thermal_level)
		return 0;
#endif
	pr_err("set thermal-level: %d num_thermal_levels: %d \n",
	       val, bcdev->num_thermal_levels);

	/*
	 * Honour the software FCC gate set by charging_enabled / restrict_chg /
	 * restrict_cur sysfs nodes. When restrict_chg_en is set (charging
	 * disabled) skip the BATT_CHG_CTRL_LIM index write and track the level;
	 * when restrict_fcc_ua caps allowed current, clamp to the nearest DT
	 * level that does not exceed the cap.
	 */
	if (bcdev->restrict_chg_en) {
		if (!bcdev->restrict_fcc_ua) {
			pr_debug("FCC gate: charging disabled, skipping level %d\n",
				 val);
			bcdev->curr_thermal_level = val;
			bcdev->applied_thermal_level = -EINVAL;
			return 0;
		}
		if (bcdev->thermal_levels && bcdev->num_dt_thermal_levels > 0 &&
		    hw_val < bcdev->num_dt_thermal_levels &&
		    bcdev->thermal_levels[hw_val] > bcdev->restrict_fcc_ua) {
			int i, clamped = bcdev->num_dt_thermal_levels - 1;

			for (i = hw_val + 1; i < bcdev->num_dt_thermal_levels; i++) {
				if (bcdev->thermal_levels[i] <= bcdev->restrict_fcc_ua) {
					clamped = i;
					break;
				}
			}
			hw_val = clamped;
		}
	}

	if (force && hw_val == bcdev->applied_thermal_level) {
		bcdev->curr_thermal_level = val;
		return 0;
	}

	rc = write_property_id(bcdev, &bcdev->psy_list[PSY_TYPE_BATTERY],
				BATT_CHG_CTRL_LIM, hw_val);
	if (rc < 0)
		pr_err("Failed to set ccl:%d, rc=%d\n", hw_val, rc);

#ifdef CONFIG_QTI_BATTERY_TAOYAO_STOCK
	if (!rc) {
		bcdev->curr_thermal_level = val;
		bcdev->applied_thermal_level = hw_val;
	}
#else
	bcdev->curr_thermal_level = val;
	if (!rc)
		bcdev->applied_thermal_level = hw_val;
#endif
	return rc;
}

static int __battery_psy_set_charge_current(struct battery_chg_dev *bcdev,
					u32 fcc_ua)
{
	/*
	 * On the taoyao/SM7325 platform the ADSP uses BATT_CHG_CTRL_LIM as a
	 * thermal-level index register, not a microamp register.  Record the
	 * requested software cap in last_fcc_ua and push the clamped thermal
	 * level index via battery_chg_apply_thermal_level().
	 */
	if (bcdev->restrict_chg_en) {
		fcc_ua = min_t(u32, fcc_ua, bcdev->restrict_fcc_ua);
		fcc_ua = min_t(u32, fcc_ua, bcdev->thermal_fcc_ua);
	}

	pr_debug("FCC gate: %u uA (restrict_chg_en=%d restrict_fcc_ua=%u)\n",
		 fcc_ua, bcdev->restrict_chg_en, bcdev->restrict_fcc_ua);
	bcdev->last_fcc_ua = fcc_ua;

	if (!READ_ONCE(bcdev->initialized) || READ_ONCE(bcdev->removing))
		return 0;

	return battery_chg_apply_thermal_level(bcdev, bcdev->curr_thermal_level,
					       true);
}

static int battery_psy_set_charge_current(struct battery_chg_dev *bcdev,
					int val)
{
	return battery_chg_apply_thermal_level(bcdev, val, false);
}

#define MIN_DISCHARGE_STEP_NS	(20 * NSEC_PER_SEC)
#define MIN_CHARGE_STEP_NS	(10 * NSEC_PER_SEC)
#define SLEEP_RESET_INTERVAL_NS	(300 * NSEC_PER_SEC)
#define COUNTER_REFRESH_NS	(5 * NSEC_PER_SEC)
#define BOOT_STABILIZE_WINDOW_NS (15 * NSEC_PER_SEC)
#define AUTH_UNLOCK_RETRY_NS	(5 * NSEC_PER_SEC)
/* Charge is considered terminated at/above this level while a charger is on. */
#define SOC_FULL_PCT		99
/*
 * A jump this large after a long suspend is a real resync, not smoother noise:
 * the pack has rested, so the gauge value replays trustworthily.
 */
#define SOC_RESYNC_PCT		8
/*
 * Boot low-SOC guard.
 *
 * While the fuel gauge is still starting, the ADSP can answer a capacity query
 * with a 1% placeholder while charge_counter reads 0, even though the cell is
 * half full. Publishing that latches the boot value, and because the
 * steady-state smoother only walks down while discharging, the display then
 * stays at 1% until the next deep-sleep resync five minutes later -- which is
 * long enough to reach the low-battery shutdown path.
 *
 * So: a Coulomb counter at or below 1% of charge_full is treated as unusable
 * (an unseeded counter cannot be told apart from an empty one), and while the
 * pack is above SOC_BOOT_GUARD_UV a suspect low reading is replaced by a
 * coarse voltage estimate. Below that voltage the reading is trusted, so a
 * genuinely empty pack still reports low and still shuts the device down.
 *
 * The voltage itself is only usable when the gauge has already measured it.
 * While the gauge is still starting, BATT_VOLT_NOW answers a fixed 3.700 V and
 * BATT_TEMP a fixed 50.0 degC next to the 1% capacity and the zero counter.
 * Deriving an OCV SOC from that placeholder published 18% for a pack that was
 * at 50% (on-device, 2026-11-16), so the placeholder triple is detected and
 * held instead of estimated.
 */
#define SOC_BOOT_GUARD_NS	(60 * NSEC_PER_SEC)
#define SOC_BOOT_SUSPECT_PCT	5
#define SOC_BOOT_GUARD_UV	3500000
/* Power-on placeholders of the ADSP battery channel. */
#define SOC_PLACEHOLDER_UV	3700000
#define SOC_PLACEHOLDER_TEMP	500	/* 50.0 degC in 0.1 degC */
#define SOC_PLACEHOLDER_FULL	4500000
#define SOC_PLACEHOLDER_COUNTER	4600000
/*
 * Provisional level published while the gauge is not ready: above the 15%
 * low-battery warning and far from the 1% shutdown path, yet low enough that it
 * is not mistaken for a healthy reading. Replaced by the first real
 * measurement, in either direction.
 */
#define SOC_HOLD_PCT		20
/* Retry cadence while the gauge is not ready. */
#define SOC_FAST_POLL_NS	(1 * NSEC_PER_SEC)

/*
 * Pick the SOC the state machine should converge on.
 *
 * The Coulomb counter is the primary source: it is the charge the pack actually
 * has left, so it follows a heavy load instead of lagging behind it. The fused
 * ADSP estimate is the fallback for the rounds where the counter cannot be used
 * (fail-safe telemetry, unseeded counter after a gauge reset).
 *
 * raw_soc < 0 means the Coulomb path was unusable this round.
 */
static int battery_soc_blend(int raw_soc, int fallback_soc)
{
	/* Unseeded counter after reset: never let it drag a healthy gauge down */
	if (raw_soc > 0 && raw_soc <= 5 && fallback_soc > 15)
		return fallback_soc;

	if (raw_soc < 0)
		return fallback_soc > 0 ? fallback_soc : 0;

	return raw_soc;
}

/*
 * An unseeded Coulomb counter reads 0 after a gauge reset, which is
 * indistinguishable from an empty pack. Anything at or below 1% of charge_full
 * is therefore treated as unusable rather than as a real 1%.
 */
static bool battery_counter_unusable(u32 charge_full, u32 charge_counter)
{
	if (!charge_full)
		return true;

	return charge_counter <= charge_full / 100;
}

/*
 * Time-based step for the steady-state display.
 *
 * One point per *read* let a slow poller lag forever: a five minute gap moved
 * the display one point while the pack drained five. Move by the number of
 * whole step_ns intervals that actually elapsed instead, and keep only the
 * sub-step remainder in last_change_ns, so a slow poller follows a real drain
 * while a fast poller still cannot move faster than one point per step_ns.
 * The caller fixes the direction (discharging only steps down, charging only
 * steps up) and target_soc bounds the movement, so a long gap cannot
 * overshoot.
 *
 * Every whole interval is consumed even when target_soc is already reached:
 * banking idle time would let a later read jump by points it did not earn
 * within the measured interval.
 */
static void battery_soc_step(struct battery_chg_dev *bcdev, int target_soc,
			     s64 step_ns, s64 now)
{
	s64 elapsed = now - bcdev->last_change_ns;
	int delta, room, steps;

	if (elapsed < step_ns)
		return;

	delta = target_soc - bcdev->last_soc;
	room = delta < 0 ? -delta : delta;
	steps = (int)(elapsed / step_ns);
	if (steps > room)
		steps = room;

	bcdev->last_change_ns += (elapsed / step_ns) * step_ns;
	if (steps <= 0)
		return;

	bcdev->last_soc += delta < 0 ? -steps : steps;
}

/*
 * The boot latch prefers the value of a usable sample (the Coulomb counter,
 * or the ADSP rescue value when the counter is clearly unseeded) over max()
 * across all samples, which remains only for the rounds where the counter was
 * unusable throughout and still protects against a low ADSP placeholder. An
 * unconditional max() re-inflated the display on every reboot by the ADSP's
 * lead over the counter (the 17:46 case: counter 25 %, ADSP 26 %).
 */
static int battery_boot_soc(struct battery_chg_dev *bcdev)
{
	return bcdev->boot_counter_soc >= 0 ? bcdev->boot_counter_soc
					    : bcdev->boot_highest_soc;
}

/* Poll faster while the gauge is still starting. */
static s64 battery_soc_poll_ns(struct battery_chg_dev *bcdev)
{
	return bcdev->gauge_not_ready ? SOC_FAST_POLL_NS : COUNTER_REFRESH_NS;
}

/*
 * Rate-limit GLINK counter polls (1s while starting, 5s steady-state) and
 * refresh charge_full until settled or whenever empty/placeholder values could
 * hide an ADSP fail-safe reset or mask the pack's real learned capacity.
 */
static void battery_soc_refresh_counters(struct battery_chg_dev *bcdev,
					 struct psy_state *pst, s64 now,
					 u32 *charge_full,
					 u32 *charge_counter)
{
	bool polled = false;
	u32 raw_full;
	int rc;

	if (!bcdev->last_counter_query_ns ||
	    (now - bcdev->last_counter_query_ns >= battery_soc_poll_ns(bcdev))) {
		polled = true;
		rc = read_property_id(bcdev, pst, BATT_CHG_COUNTER);
		if (rc >= 0) {
			bcdev->last_counter_query_ns = now;
			bcdev->cached_charge_counter = pst->prop[BATT_CHG_COUNTER];
		} else if (bcdev->last_counter_query_ns) {
			bcdev->last_counter_query_ns = now;
		}
	}
	*charge_counter = bcdev->last_counter_query_ns ?
			  bcdev->cached_charge_counter : pst->prop[BATT_CHG_COUNTER];

	if (!bcdev->cached_charge_full ||
	    (polled && (!bcdev->boot_stabilized || bcdev->boot_provisional ||
			bcdev->failsafe_recovering || *charge_counter == 0 ||
			*charge_counter == SOC_PLACEHOLDER_COUNTER ||
			bcdev->cached_charge_full == SOC_PLACEHOLDER_FULL))) {
		rc = read_property_id(bcdev, pst, BATT_CHG_FULL);
		if (rc >= 0) {
			raw_full = pst->prop[BATT_CHG_FULL];
			if (raw_full == 0)
				bcdev->cached_charge_full = 0;
			else if (!(raw_full == SOC_PLACEHOLDER_FULL &&
				   *charge_counter == SOC_PLACEHOLDER_COUNTER))
				bcdev->cached_charge_full = raw_full;
		}
	}

	raw_full = pst->prop[BATT_CHG_FULL];
	if (raw_full == SOC_PLACEHOLDER_FULL &&
	    *charge_counter == SOC_PLACEHOLDER_COUNTER)
		*charge_full = raw_full;
	else
		*charge_full = bcdev->cached_charge_full ?
			       bcdev->cached_charge_full : raw_full;
}

/*
 * True when the battery channel is still answering with its power-on
 * placeholders: an unseeded counter (or 4500/4600 mAh dummy tuple) plus the
 * fixed 3.700 V. Temperature is a second confirmation when the ADSP answers it,
 * so a real 3.700 V reading on a nearly empty pack (normal temperature) is
 * still treated as a measurement.
 */
static bool battery_gauge_not_ready(struct battery_chg_dev *bcdev,
				    struct psy_state *pst, u32 charge_full,
				    u32 charge_counter)
{
	bool counter_placeholder;
	u32 temp;

	counter_placeholder =
		battery_counter_unusable(charge_full, charge_counter) ||
		(charge_full == SOC_PLACEHOLDER_FULL &&
		 charge_counter == SOC_PLACEHOLDER_COUNTER);
	if (!counter_placeholder)
		return false;

	if (read_property_id(bcdev, pst, BATT_VOLT_NOW) < 0)
		return false;

	if (pst->prop[BATT_VOLT_NOW] != SOC_PLACEHOLDER_UV)
		return false;

	if (read_property_id(bcdev, pst, BATT_TEMP) >= 0) {
		temp = pst->prop[BATT_TEMP];
		if (temp && temp != SOC_PLACEHOLDER_TEMP)
			return false;
	}

	return true;
}

/*
 * Coarse single-cell Li-ion OCV table, consulted only to replace an implausible
 * boot reading. Deliberately conservative: it never returns a high value for a
 * low voltage, and the caller only uses it above SOC_BOOT_GUARD_UV.
 */
static int battery_soc_from_voltage(u32 uv)
{
	static const struct {
		u32 uv;
		u8 soc;
	} table[] = {
		{ 4160000, 100 }, { 4100000, 92 }, { 4050000, 85 },
		{ 4000000, 78 },  { 3960000, 73 },  { 3920000, 67 },
		{ 3900000, 62 },  { 3870000, 55 },  { 3840000, 48 },
		{ 3820000, 43 },  { 3800000, 40 },  { 3780000, 35 },
		{ 3760000, 30 },  { 3740000, 27 },  { 3710000, 22 },
		{ 3680000, 18 },  { 3640000, 13 },  { 3580000, 9 },
		{ 3500000, 4 },
	};
	unsigned int i;

	if (!uv)
		return -1;

	for (i = 0; i < ARRAY_SIZE(table); i++)
		if (uv >= table[i].uv)
			return table[i].soc;

	return 0;
}

/*
 * Replace a suspect low reading while the pack is clearly not empty.
 *
 * Returns the value to publish. *guarded is set when the reading was rejected,
 * which tells the caller to keep the boot window open (or to hold the last
 * value in steady state) instead of latching the placeholder.
 */
static int battery_soc_boot_guard(struct battery_chg_dev *bcdev,
				  struct psy_state *pst, int soc,
				  u32 charge_full, u32 charge_counter,
				  bool is_charging, s64 now, bool *guarded)
{
	u32 uv, guard_uv;
	int vsoc;

	*guarded = false;

	/*
	 * The gauge is still starting: capacity, voltage and temperature are
	 * all placeholders, so neither the 1% capacity nor an OCV guess from
	 * 3.700 V means anything. The XM channel's soc_decimal cannot help
	 * either -- it is only the fractional part of the pack's SOC (99 at
	 * 41.99%), so it carries no level. Publish a provisional mid value and
	 * keep the boot window open so the first real measurement replaces it.
	 */
	if (battery_gauge_not_ready(bcdev, pst, charge_full, charge_counter)) {
		bcdev->gauge_not_ready = true;
		*guarded = true;

		pr_info_ratelimited("qti_battery_charger: gauge not ready (counter=%u, %u uV, %u mC), holding %d%%\n",
				    charge_counter, pst->prop[BATT_VOLT_NOW],
				    pst->prop[BATT_TEMP], SOC_HOLD_PCT);
		return SOC_HOLD_PCT;
	}
	bcdev->gauge_not_ready = false;

	if (soc > SOC_BOOT_SUSPECT_PCT)
		return soc;

	/*
	 * On a charger in steady state a low reading is plausible; do not
	 * second-guess it. During early boot or while still holding a
	 * provisional pre-plug-in latch, however, the ADSP can report 1% while
	 * VBAT/temp are already real; keep guarding suspect <= 5% readings
	 * until real telemetry replaces the provisional latch.
	 */
	if (is_charging && bcdev->boot_stabilized && !bcdev->boot_provisional)
		return soc;

	/* Refresh voltage instead of trusting a stale cached value. */
	if (!bcdev->last_volt_query_ns ||
	    now - bcdev->last_volt_query_ns >= battery_soc_poll_ns(bcdev)) {
		if (read_property_id(bcdev, pst, BATT_VOLT_NOW) < 0) {
			/*
			 * The voltage could not be verified, so a low capacity
			 * reading cannot be told apart from the placeholder.
			 * Hold instead of publishing 1% at boot; in steady
			 * state *guarded makes the caller keep last_soc.
			 */
			if (bcdev->last_volt_query_ns)
				bcdev->last_volt_query_ns = now;
			bcdev->gauge_not_ready = !bcdev->boot_stabilized;
			*guarded = true;
			return bcdev->boot_stabilized ? soc : SOC_HOLD_PCT;
		}
		bcdev->last_volt_query_ns = now;
	}
	uv = pst->prop[BATT_VOLT_NOW];

	/*
	 * Zero voltage at boot means telemetry is not ready yet: hold
	 * SOC_HOLD_PCT instead of leaking 1% to Android. Real empty cells
	 * report ~3.0..3.4 V and are trusted as-is.
	 */
	if (!uv) {
		if (!bcdev->boot_stabilized) {
			bcdev->gauge_not_ready = true;
			*guarded = true;
			return SOC_HOLD_PCT;
		}
		return soc;
	}

	/*
	 * While charging at boot, terminal VBAT sits above OCV by I*R drop.
	 * Subtract a conservative 200 mV margin so a truly empty charging cell
	 * still reports low while a charged cell beats SOC_BOOT_GUARD_UV.
	 */
	guard_uv = is_charging ? (uv > 200000 ? uv - 200000 : 0) : uv;
	if (guard_uv < SOC_BOOT_GUARD_UV)
		return soc;

	vsoc = battery_soc_from_voltage(guard_uv);
	if (vsoc <= soc)
		return soc;

	*guarded = true;
	pr_info("qti_battery_charger: suspect low SOC (%d%%, counter=%u uAh, %u uV, chg=%d), using %d%%\n",
		soc, charge_counter, uv, is_charging, vsoc);
	return vsoc;
}

/*
 * Some aftermarket fuel gauges do not implement the digest challenge used by
 * the userspace batterysecret daemon: the ADSP echoes the 32-byte challenge
 * back instead of returning a keyed HMAC, so the daemon can never set
 * authentic=1. While authentic stays 0 the ADSP keeps the gauge in fail-safe
 * and reports charge_full=0 / charge_counter=0, which makes the SOC unusable.
 *
 * Ask the ADSP to enable the gauge directly, but only while the counters
 * still report that exact fail-safe signature (never on healthy telemetry)
 * and at most once every AUTH_UNLOCK_RETRY_NS.
 */
static void battery_try_unlock_failsafe(struct battery_chg_dev *bcdev,
					struct psy_state *pst,
					u32 *charge_full, u32 *charge_counter)
{
	struct psy_state *xm_pst = &bcdev->psy_list[PSY_TYPE_XM];
	s64 now = ktime_get_boottime_ns();
	int rc;

	if (bcdev->last_auth_unlock_ns &&
	    now - bcdev->last_auth_unlock_ns < AUTH_UNLOCK_RETRY_NS)
		return;

	bcdev->last_auth_unlock_ns = now;

	/*
	 * When charge_full is populated (> 0) and only the counter is unseeded
	 * during boot, verify authentic first so we only re-write 1 if the
	 * ADSP gauge dropped/missed initialization. When both counters are 0,
	 * the ADSP can still report authentic=1 while fail-safe is active, so
	 * re-assert unconditionally.
	 */
	if (*charge_full > 0) {
		rc = read_property_id(bcdev, xm_pst, XM_PROP_AUTHENTIC);
		if (rc >= 0 && xm_pst->prop[XM_PROP_AUTHENTIC] == 1)
			return;
	}

	rc = write_property_id(bcdev, xm_pst, XM_PROP_AUTHENTIC, 1);
	if (rc < 0) {
		pr_err_ratelimited("qti_battery_charger: fuel gauge unlock failed, rc=%d\n",
				   rc);
		return;
	}

	if (!bcdev->auth_unlock_logged) {
		bcdev->auth_unlock_logged = true;
		pr_warn("qti_battery_charger: fuel gauge digest unsupported, forcing authentic=1 (fail-safe recovery)\n");
	}

	/* Refresh the counters so this call can already report a real SOC */
	rc = read_property_id(bcdev, pst, BATT_CHG_FULL);
	if (rc >= 0 && pst->prop[BATT_CHG_FULL] > 0)
		bcdev->cached_charge_full = pst->prop[BATT_CHG_FULL];

	rc = read_property_id(bcdev, pst, BATT_CHG_COUNTER);
	if (rc >= 0)
		bcdev->cached_charge_counter = pst->prop[BATT_CHG_COUNTER];

	*charge_full = bcdev->cached_charge_full;
	*charge_counter = bcdev->cached_charge_counter;
}

static void battery_soc_boot_work(struct work_struct *work)
{
	struct battery_chg_dev *bcdev = container_of(work,
					struct battery_chg_dev, boot_soc_work.work);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_BATTERY];
	unsigned long flags;
	s64 now;
	int rc, raw_soc, fallback_soc, target_soc;
	u32 charge_full, charge_counter, max_valid_counter;
	bool is_charging, is_failsafe_100, is_failsafe_low, gauge_failsafe;
	bool is_failsafe_chg, should_lock = false;
	bool guarded = false, was_not_ready;
	unsigned int retry_delay_ms = 4000;

	if (!bcdev->use_charge_counter_soc_calib)
		return;

	/* All GLINK reads happen OUTSIDE the spinlock */
	now = ktime_get_boottime_ns();
	was_not_ready = bcdev->gauge_not_ready;

	battery_soc_refresh_counters(bcdev, pst, now, &charge_full,
				     &charge_counter);

	/* 3. Rate-limit reading BATT_CAPACITY over GLINK (at most once every 5s) */
	if (!bcdev->last_capacity_query_ns ||
	    (now - bcdev->last_capacity_query_ns >= battery_soc_poll_ns(bcdev))) {
		rc = read_property_id(bcdev, pst, BATT_CAPACITY);
		if (rc >= 0) {
			bcdev->last_capacity_query_ns = now;
			bcdev->cached_capacity = pst->prop[BATT_CAPACITY];
		} else if (bcdev->last_capacity_query_ns) {
			bcdev->last_capacity_query_ns = now;
		}
	}
#if defined(CONFIG_BQ_FUEL_GAUGE)
	fallback_soc = (bcdev->last_capacity_query_ns ? bcdev->cached_capacity : pst->prop[BATT_CAPACITY]) / 100;
#else
	fallback_soc = DIV_ROUND_CLOSEST(bcdev->last_capacity_query_ns ? bcdev->cached_capacity : pst->prop[BATT_CAPACITY], 100);
#endif

	/* A corrupt ADSP capacity must never reach the display */
	fallback_soc = clamp_t(int, fallback_soc, 0, 100);

	if (!bcdev->boot_stabilized &&
	    pst->prop[BATT_STATUS] == POWER_SUPPLY_STATUS_UNKNOWN)
		read_property_id(bcdev, pst, BATT_STATUS);

	is_charging = (pst->prop[BATT_STATUS] == POWER_SUPPLY_STATUS_CHARGING ||
		       pst->prop[BATT_STATUS] == POWER_SUPPLY_STATUS_FULL ||
		       bcdev->psy_list[PSY_TYPE_USB].prop[USB_ONLINE]);

	/* Zero counters or boot-time unseeded low SOC mean the gauge may still be locked */
	if ((charge_full == 0 && charge_counter == 0) ||
	    (!bcdev->boot_stabilized && fallback_soc <= SOC_BOOT_SUSPECT_PCT &&
	     battery_counter_unusable(charge_full, charge_counter)))
		battery_try_unlock_failsafe(bcdev, pst, &charge_full,
					    &charge_counter);

	/* Allow +5% float headroom when fully charged, clamped to 100% */
	max_valid_counter = charge_full + (charge_full / 20);
	gauge_failsafe = (charge_full == 0 && charge_counter == 0);
	is_failsafe_100 = (!is_charging && fallback_soc >= 100 &&
			   (charge_counter == 0 || charge_counter > max_valid_counter));
	is_failsafe_low = (!is_charging && fallback_soc > 0 && gauge_failsafe);
	is_failsafe_chg = (is_charging && gauge_failsafe &&
			   (fallback_soc >= 100 || fallback_soc <= SOC_BOOT_SUSPECT_PCT));

	/*
	 * Calculate raw Coulomb-counter SOC with calibration sanity check.
	 * If charge_counter has not yet restored state (e.g. unseeded reset value
	 * yielding raw_soc <= 5% while PMIC OCV fallback_soc is healthy > 15%),
	 * or if fallback_soc is not yet valid (> 0), discard raw_soc as uncalibrated.
	 * Only allow +5% float headroom when actively connected to a charger.
	 * While discharging, reject uncalibrated counter overflow (> charge_full).
	 */
	if (!battery_counter_unusable(charge_full, charge_counter) &&
	    charge_counter <= max_valid_counter) {
		raw_soc = DIV_ROUND_CLOSEST_ULL((u64)charge_counter * 100, charge_full);
		raw_soc = clamp_t(int, raw_soc, 0, 100);
	} else {
		raw_soc = -1;
	}

	target_soc = battery_soc_blend(raw_soc, fallback_soc);

	target_soc = battery_soc_boot_guard(bcdev, pst, target_soc,
					    charge_full, charge_counter,
					    is_charging, now, &guarded);

	spin_lock_irqsave(&bcdev->soc_lock, flags);
	if (bcdev->boot_stabilized) {
		spin_unlock_irqrestore(&bcdev->soc_lock, flags);
		return;
	}
	if (gauge_failsafe)
		bcdev->failsafe_recovering = true;

	/* Check verified dead battery at boot (discharging, 0%/0% confirmed twice) */
	if (!is_charging && target_soc == 0 && fallback_soc == 0) {
		bcdev->boot_zero_count++;
		if (bcdev->boot_zero_count >= 2) {
			bcdev->last_soc = 0;
			bcdev->last_change_ns = now;
			bcdev->boot_stabilized = true;
			should_lock = true;
			pr_info("qti_battery_charger: verified dead battery at boot (0%%)\n");
		}
	} else {
		bcdev->boot_zero_count = 0;
	}

	/*
	 * A rejected placeholder must not be latched: keep the window open and
	 * retry, then latch the estimate once and let the one-shot provisional
	 * correction take over when real telemetry arrives.
	 */
	if (guarded && now < SOC_BOOT_GUARD_NS) {
		if (!delayed_work_pending(&bcdev->boot_soc_work))
			schedule_delayed_work(&bcdev->boot_soc_work,
					      msecs_to_jiffies(1000));
		spin_unlock_irqrestore(&bcdev->soc_lock, flags);
		return;
	}

	if (guarded && !should_lock) {
		bcdev->last_soc = target_soc;
		bcdev->last_change_ns = now;
		bcdev->boot_stabilized = true;
		bcdev->boot_provisional = true;
		should_lock = true;
		pr_warn("qti_battery_charger: gauge still invalid after %lld ms, provisional SOC %d%%\n",
			ktime_to_ms(now), target_soc);
	}

	if (!should_lock) {
		/*
		 * If telemetry is unready (fallback_soc <= 0) or stuck in ADSP fail-safe
		 * (is_failsafe_100/is_failsafe_low/is_failsafe_chg), do not count sample
		 * or latch boot_highest_soc.
		 */
		if (raw_soc < 0 &&
		    (fallback_soc <= 0 || is_failsafe_100 || is_failsafe_low || is_failsafe_chg) &&
		    now < BOOT_STABILIZE_WINDOW_NS) {
			if (is_failsafe_100 || is_failsafe_low || is_failsafe_chg)
				pr_warn_ratelimited("qti_battery_charger: ADSP fail-safe active (cc=%u, fallback=%d%%); retrying\n",
						    charge_counter, fallback_soc);
			if (!delayed_work_pending(&bcdev->boot_soc_work))
				schedule_delayed_work(&bcdev->boot_soc_work, msecs_to_jiffies(1000));
			spin_unlock_irqrestore(&bcdev->soc_lock, flags);
			return;
		}

		/*
		 * If 15s window expired without any valid sample ever arriving
		 * (boot_highest_soc remains -1), do NOT lock boot_stabilized at 0% or 100%.
		 * Apply progressive backoff (5s up to 60s, then 30s) to eliminate wakeups.
		 */
		if (now >= BOOT_STABILIZE_WINDOW_NS && bcdev->boot_highest_soc < 0 &&
		    raw_soc < 0 &&
		    (fallback_soc <= 0 || is_failsafe_100 || is_failsafe_low || is_failsafe_chg)) {
			unsigned int failsafe_delay_ms = (now < (60 * NSEC_PER_SEC)) ? 5000 : 30000;
			if (!delayed_work_pending(&bcdev->boot_soc_work))
				schedule_delayed_work(&bcdev->boot_soc_work, msecs_to_jiffies(failsafe_delay_ms));
			spin_unlock_irqrestore(&bcdev->soc_lock, flags);
			return;
		}

		bcdev->boot_samples++;
		if (raw_soc >= 0)
			bcdev->boot_counter_soc = target_soc;
		if (target_soc > bcdev->boot_highest_soc)
			bcdev->boot_highest_soc = target_soc;

		if (bcdev->boot_samples >= 3 ||
		    (now >= BOOT_STABILIZE_WINDOW_NS &&
		     (bcdev->boot_samples >= 2 || raw_soc >= 0)) ||
		    (is_charging && !gauge_failsafe &&
		     (raw_soc >= 0 || target_soc > SOC_BOOT_SUSPECT_PCT))) {
			bcdev->last_soc = clamp_t(int, battery_boot_soc(bcdev), 0, 100);
			bcdev->last_change_ns = now;
			bcdev->boot_stabilized = true;
			if (!gauge_failsafe)
				bcdev->failsafe_recovering = false;
			should_lock = true;
			pr_info("qti_battery_charger: boot SOC stabilized at %d%% (samples=%d, elapsed=%lld ms)\n",
				bcdev->last_soc, bcdev->boot_samples, ktime_to_ms(now));
		} else {
			if (raw_soc < 0)
				retry_delay_ms = 1000;
			if (!delayed_work_pending(&bcdev->boot_soc_work))
				schedule_delayed_work(&bcdev->boot_soc_work, msecs_to_jiffies(retry_delay_ms));
		}
	}
	spin_unlock_irqrestore(&bcdev->soc_lock, flags);

	if ((should_lock || (was_not_ready && !bcdev->gauge_not_ready)) &&
	    pst->psy)
		power_supply_changed(pst->psy);
}

static int battery_soc_from_charge_counter(struct battery_chg_dev *bcdev,
					      struct psy_state *pst,
					      int fallback_soc)
{
	u32 charge_full, charge_counter, max_valid_counter;
	int raw_soc, target_soc;
	bool is_charging, is_failsafe_100, is_failsafe_low, gauge_failsafe;
	bool is_failsafe_chg, recovered = false, guarded = false;
	unsigned long flags;
	s64 now, elapsed;

	if (!bcdev->use_charge_counter_soc_calib)
		return fallback_soc;

	/* A corrupt ADSP capacity must never reach the display */
	fallback_soc = clamp_t(int, fallback_soc, 0, 100);

	now = ktime_get_boottime_ns();

	battery_soc_refresh_counters(bcdev, pst, now, &charge_full,
				     &charge_counter);

	/* 3. Determine if charging or discharging */
	if (!bcdev->boot_stabilized &&
	    pst->prop[BATT_STATUS] == POWER_SUPPLY_STATUS_UNKNOWN)
		read_property_id(bcdev, pst, BATT_STATUS);

	is_charging = (pst->prop[BATT_STATUS] == POWER_SUPPLY_STATUS_CHARGING ||
		       pst->prop[BATT_STATUS] == POWER_SUPPLY_STATUS_FULL ||
		       bcdev->psy_list[PSY_TYPE_USB].prop[USB_ONLINE]);

	/* Zero counters or boot-time unseeded low SOC mean the gauge may still be locked */
	if ((charge_full == 0 && charge_counter == 0) ||
	    (!bcdev->boot_stabilized && fallback_soc <= SOC_BOOT_SUSPECT_PCT &&
	     battery_counter_unusable(charge_full, charge_counter)))
		battery_try_unlock_failsafe(bcdev, pst, &charge_full,
					    &charge_counter);

	/* Allow +5% float headroom when fully charged, clamped to 100% */
	max_valid_counter = charge_full + (charge_full / 20);
	is_failsafe_100 = (!is_charging && fallback_soc >= 100 &&
			   (charge_counter == 0 || charge_counter > max_valid_counter));
	gauge_failsafe = (charge_full == 0 && charge_counter == 0);
	is_failsafe_low = (!is_charging && fallback_soc > 0 && gauge_failsafe);
	is_failsafe_chg = (is_charging && gauge_failsafe &&
			   (fallback_soc >= 100 || fallback_soc <= SOC_BOOT_SUSPECT_PCT));

	/*
	 * Calculate raw Coulomb-counter SOC; battery_soc_blend() then prefers it
	 * over the fused ADSP estimate. An unusable counter (fail-safe, unseeded
	 * after reset) is reported as raw_soc < 0 instead of being coerced to a
	 * percentage, so it can never win.
	 */
	if (!battery_counter_unusable(charge_full, charge_counter) &&
	    charge_counter <= max_valid_counter) {
		raw_soc = DIV_ROUND_CLOSEST_ULL((u64)charge_counter * 100, charge_full);
		raw_soc = clamp_t(int, raw_soc, 0, 100);
	} else {
		raw_soc = -1;
	}

	target_soc = battery_soc_blend(raw_soc, fallback_soc);

	/*
	 * Reject a placeholder low reading before it can move the display; see
	 * the SOC_BOOT_GUARD_* comment. Cheap unless the value is suspect.
	 */
	target_soc = battery_soc_boot_guard(bcdev, pst, target_soc,
					    charge_full, charge_counter,
					    is_charging, now, &guarded);

	/* 5. State machine under soc_lock */
	spin_lock_irqsave(&bcdev->soc_lock, flags);

	if (gauge_failsafe) {
		bcdev->failsafe_recovering = true;
	} else if (bcdev->failsafe_recovering && charge_full > 0 && !guarded &&
		   !is_failsafe_100 && !is_failsafe_low && !is_failsafe_chg &&
		   !(raw_soc < 0 &&
		     (target_soc == 0 || target_soc >= 100 ||
		      (is_charging && target_soc <= SOC_BOOT_SUSPECT_PCT)))) {
		if (bcdev->boot_stabilized)
			recovered = true;
		bcdev->failsafe_recovering = false;
	}

	if (!bcdev->boot_stabilized) {
		/*
		 * Charger connected at boot with valid (non-placeholder)
		 * telemetry: immediately short-circuit to steady-state.
		 * Never latch an unverified suspect low SOC (<= 5% with
		 * unusable counter) on sample #1.
		 */
		if (is_charging && target_soc > 0 && !gauge_failsafe &&
		    !guarded &&
		    (raw_soc >= 0 || target_soc > SOC_BOOT_SUSPECT_PCT)) {
			bcdev->last_soc = target_soc;
			bcdev->last_change_ns = now;
			bcdev->boot_stabilized = true;
			spin_unlock_irqrestore(&bcdev->soc_lock, flags);
			pr_info("qti_battery_charger: boot on charger, latched SOC: %d%%\n", bcdev->last_soc);
			return target_soc;
		}

		/* Check verified dead battery at boot (discharging, 0%/0% confirmed twice) */
		if (!is_charging && target_soc == 0 && fallback_soc == 0) {
			bcdev->boot_zero_count++;
			if (bcdev->boot_zero_count >= 2) {
				bcdev->last_soc = 0;
				bcdev->last_change_ns = now;
				bcdev->boot_stabilized = true;
				spin_unlock_irqrestore(&bcdev->soc_lock, flags);
				pr_info("qti_battery_charger: confirmed dead battery at boot (0%%)\n");
				return 0;
			}
		} else {
			bcdev->boot_zero_count = 0;
		}

		/*
		 * A rejected placeholder must not be latched: keep the window open
		 * and retry, then latch the estimate once and let the one-shot
		 * provisional correction take over when real telemetry arrives.
		 */
		if (guarded && now < SOC_BOOT_GUARD_NS) {
			if (!delayed_work_pending(&bcdev->boot_soc_work))
				schedule_delayed_work(&bcdev->boot_soc_work,
						      msecs_to_jiffies(1000));
			spin_unlock_irqrestore(&bcdev->soc_lock, flags);
			return target_soc;
		}

		if (guarded) {
			bcdev->last_soc = target_soc;
			bcdev->last_change_ns = now;
			bcdev->boot_stabilized = true;
			bcdev->boot_provisional = true;
			spin_unlock_irqrestore(&bcdev->soc_lock, flags);
			pr_warn("qti_battery_charger: gauge still invalid after %lld ms, provisional SOC %d%%\n",
				ktime_to_ms(now), target_soc);
			return target_soc;
		}

		/*
		 * If telemetry is unready (fallback_soc <= 0) or stuck in ADSP fail-safe
		 * (is_failsafe_100/is_failsafe_low/is_failsafe_chg), do NOT latch
		 * boot_highest_soc to 0 or 100. Return fallback_soc directly and let
		 * boot_soc_work retry until valid telemetry arrives.
		 */
		if (raw_soc < 0 &&
		    (fallback_soc <= 0 || is_failsafe_100 || is_failsafe_low || is_failsafe_chg) &&
		    now < BOOT_STABILIZE_WINDOW_NS) {
			if (is_failsafe_100 || is_failsafe_low || is_failsafe_chg)
				pr_warn_ratelimited("qti_battery_charger: ADSP fail-safe active (cc=%u, fallback=%d%%); retrying\n",
						    charge_counter, fallback_soc);
			if (!delayed_work_pending(&bcdev->boot_soc_work))
				schedule_delayed_work(&bcdev->boot_soc_work, msecs_to_jiffies(1000));
			spin_unlock_irqrestore(&bcdev->soc_lock, flags);
			return fallback_soc;
		}

		/*
		 * If 15s window expired without any valid sample ever arriving
		 * (boot_highest_soc remains -1), do NOT lock boot_stabilized at 0% or 100%.
		 * Apply progressive backoff (5s up to 60s, then 30s) and return live fallback_soc.
		 */
		if (now >= BOOT_STABILIZE_WINDOW_NS && bcdev->boot_highest_soc < 0 &&
		    raw_soc < 0 &&
		    (fallback_soc <= 0 || is_failsafe_100 || is_failsafe_low || is_failsafe_chg)) {
			unsigned int failsafe_delay_ms = (now < (60 * NSEC_PER_SEC)) ? 5000 : 30000;
			if (!delayed_work_pending(&bcdev->boot_soc_work))
				schedule_delayed_work(&bcdev->boot_soc_work, msecs_to_jiffies(failsafe_delay_ms));
			spin_unlock_irqrestore(&bcdev->soc_lock, flags);
			return fallback_soc;
		}

		bcdev->boot_samples++;
		if (raw_soc >= 0)
			bcdev->boot_counter_soc = target_soc;
		if (target_soc > bcdev->boot_highest_soc)
			bcdev->boot_highest_soc = target_soc;

		/* Check if window has elapsed or enough samples collected */
		if (bcdev->boot_samples >= 3 ||
		    (now >= BOOT_STABILIZE_WINDOW_NS &&
		     (bcdev->boot_samples >= 2 || raw_soc >= 0))) {
			bcdev->last_soc = clamp_t(int, battery_boot_soc(bcdev), 0, 100);
			bcdev->last_change_ns = now;
			bcdev->boot_stabilized = true;
			pr_info("qti_battery_charger: boot window ended, locked SOC: %d%%\n", bcdev->last_soc);
			spin_unlock_irqrestore(&bcdev->soc_lock, flags);
			return bcdev->last_soc;
		}

		if (!delayed_work_pending(&bcdev->boot_soc_work))
			schedule_delayed_work(&bcdev->boot_soc_work,
					      msecs_to_jiffies(raw_soc < 0 ? 1000 : 4000));

		/* Organic userspace query during boot window returns the best
		 * sample so far: the counter as soon as it is usable. */
		spin_unlock_irqrestore(&bcdev->soc_lock, flags);
		return battery_boot_soc(bcdev);
	}

	/*
	 * The gauge just came back from ADSP fail-safe. The smoothed value is
	 * still pinned at the fail-safe reading (usually 1%), so resync instead
	 * of ramp-stepping (which would need hours to climb back).
	 */
	if (recovered) {
		if (!guarded)
			bcdev->boot_provisional = false;
		bcdev->auth_unlock_logged = false;
		bcdev->last_soc = target_soc;
		bcdev->last_change_ns = now;
		spin_unlock_irqrestore(&bcdev->soc_lock, flags);
		pr_info("qti_battery_charger: fuel gauge recovered, resync SOC to %d%%\n",
			target_soc);
		return target_soc;
	}

	/* 6. Critical empty override (steady-state):
	 * ONLY pass 0% through immediately if the device is DISCHARGING,
	 * previously was already near empty (<= 2%), and BOTH target_soc
	 * and fallback_soc confirm 0%.
	 * NEVER force 0% while charging (which caused the 'reset to 0% at 5%' bug)!
	 */
	if (!is_charging && target_soc == 0 && fallback_soc == 0 && bcdev->last_soc <= 2) {
		bcdev->last_soc = 0;
		bcdev->last_change_ns = now;
		spin_unlock_irqrestore(&bcdev->soc_lock, flags);
		return 0;
	}

	elapsed = now - bcdev->last_change_ns;

	/*
	 * A rejected low reading in steady state freezes the display instead of
	 * walking it down to the placeholder; the value resumes from real
	 * telemetry once the gauge answers again.
	 */
	if (guarded) {
		spin_unlock_irqrestore(&bcdev->soc_lock, flags);
		return bcdev->last_soc;
	}

	/*
	 * One-shot correction of a provisional boot latch: replace the
	 * hold/OCV estimate with real telemetry in either direction as soon as
	 * an unguarded measurement arrives, but never overwrite it with a
	 * fail-safe reading or an unseeded suspect low SOC on charger plug-in.
	 */
	if (bcdev->boot_provisional) {
		if ((is_charging && raw_soc < 0 &&
		     target_soc <= SOC_BOOT_SUSPECT_PCT) ||
		    is_failsafe_100 || is_failsafe_low || is_failsafe_chg) {
			spin_unlock_irqrestore(&bcdev->soc_lock, flags);
			return bcdev->last_soc;
		}
		bcdev->last_soc = target_soc;
		bcdev->last_change_ns = now;
		bcdev->boot_provisional = false;
		spin_unlock_irqrestore(&bcdev->soc_lock, flags);
		pr_info("qti_battery_charger: provisional boot SOC corrected to %d%%\n",
			target_soc);
		return target_soc;
	}

	/*
	 * Charge termination: as soon as the counter and the charger agree that
	 * the pack is full, walk the reported value up to 100%. Closing the
	 * last points through the same one-per-step smoother as the rest of the
	 * curve keeps the UI monotonic, while never stopping short: without this
	 * the Coulomb ratio is capped by charge_full (design capacity), so an aged
	 * or replacement cell plateaus a few points short and only reaches 100%
	 * after a reboot.
	 */
	if (is_charging && (target_soc >= SOC_FULL_PCT ||
			    pst->prop[BATT_STATUS] == POWER_SUPPLY_STATUS_FULL)) {
		battery_soc_step(bcdev, 100, MIN_CHARGE_STEP_NS, now);
		target_soc = clamp_t(int, bcdev->last_soc, 0, 100);
		spin_unlock_irqrestore(&bcdev->soc_lock, flags);
		return target_soc;
	}

	/*
	 * Deep sleep resync: after a long suspend the cell is rested, so the
	 * gauge value replays trustworthily again. Two guards keep this from
	 * reintroducing the artifacts the smoother exists to hide:
	 *  - only jump on a disagreement larger than the resync margin, so a
	 *    stale timestamp cannot push a few points through;
	 *  - while discharging only ever resync downwards. The gauge recovering
	 *    upwards after a rest is physically reasonable but reads as the
	 *    "10% became 13% while idle" bug, and there is no charging input to
	 *    explain it.
	 */
	if (elapsed > SLEEP_RESET_INTERVAL_NS &&
	    abs(target_soc - bcdev->last_soc) >= SOC_RESYNC_PCT &&
	    (is_charging || target_soc < bcdev->last_soc)) {
		bcdev->last_soc = target_soc;
		bcdev->last_change_ns = now;
		spin_unlock_irqrestore(&bcdev->soc_lock, flags);
		return target_soc;
	}

	/* 8. Steady-state monotonic smoother. A read that is already at the
	 * target still consumes its time so idle intervals cannot bank up; a
	 * read whose target is on the forbidden side is left alone so the
	 * resync below still sees the true time since the last change. */
	if (is_charging) {
		if (target_soc >= bcdev->last_soc)
			battery_soc_step(bcdev, target_soc,
					 MIN_CHARGE_STEP_NS, now);
	} else {
		if (target_soc <= bcdev->last_soc)
			battery_soc_step(bcdev, target_soc,
					 MIN_DISCHARGE_STEP_NS, now);
	}

	target_soc = clamp_t(int, bcdev->last_soc, 0, 100);
	spin_unlock_irqrestore(&bcdev->soc_lock, flags);

	return target_soc;
}

#ifdef CONFIG_QTI_BATTERY_TAOYAO_STOCK
/* Recovered from the stock kernel's mi_power_save_battery_cave(). */
static u8 taoyao_power_mode = 1;

static ssize_t power_mode_show(struct class *class,
			       struct class_attribute *attr, char *buf)
{
	return scnprintf(buf, PAGE_SIZE, "%u\n", READ_ONCE(taoyao_power_mode));
}

static ssize_t power_mode_store(struct class *class,
				struct class_attribute *attr,
				const char *buf, size_t count)
{
	unsigned long long mode;

	if (kstrtoull(buf, 10, &mode))
		return -EINVAL;
	WRITE_ONCE(taoyao_power_mode, (u8)mode);
	return count;
}
static struct class_attribute class_attr_power_mode =
	__ATTR(power_mode, 0664, power_mode_show, power_mode_store);

static void taoyao_power_class_destroy(void *data)
{
	struct class *class = data;

	class_remove_file(class, &class_attr_power_mode);
	class_destroy(class);
}

static int taoyao_power_class_init(struct device *dev)
{
	struct class *class;
	int rc;

	BUILD_BUG_ON(XM_PROP_SOC_DECIMAL != 5);
	BUILD_BUG_ON(XM_PROP_FASTCHGMODE != 62);
	BUILD_BUG_ON(XM_PROP_APDO_MAX != 63);
	BUILD_BUG_ON(XM_PROP_FG1_RM != 79);
	BUILD_BUG_ON(XM_PROP_SHIPMODE_COUNT_RESET != 91);
	BUILD_BUG_ON(XM_PROP_LAST_NODE != 95);
	BUILD_BUG_ON(XM_PROP_MAX != 96);

	class = class_create(THIS_MODULE, "power_debug");
	if (IS_ERR(class))
		return PTR_ERR(class);
	rc = class_create_file(class, &class_attr_power_mode);
	if (rc) {
		class_destroy(class);
		return rc;
	}
	return devm_add_action_or_reset(dev, taoyao_power_class_destroy, class);
}

static int taoyao_power_save_soc(int soc)
{
	u8 mode = READ_ONCE(taoyao_power_mode);
	s64 adjusted = soc;

	if (mode < 2 || mode > 4)
		return soc;
	if (soc >= 21)
		adjusted = div_s64((s64)soc * 100 - 1894, 107) + 25;
	else if (soc >= 0)
		adjusted = div_s64((s64)soc * 100 + 79, 80);
	return clamp_t(s64, adjusted, 0, 100);
}
#endif

/* ---------------------------------------------------------------- */
/* Battery resilience layer: detect, hold briefly, re-read, report.  */
/* ---------------------------------------------------------------- */

static bool batt_res_fresh(s64 ts, s64 now)
{
	return ts && now - ts <= BATT_RES_RAW_TTL_NS;
}

static const char *batt_res_kind_name(int kind)
{
	switch (kind) {
	case BATT_RES_PLACEHOLDER:
		return "placeholder";
	case BATT_RES_COLD:
		return "cold";
	default:
		return "none";
	}
}

/* Refresh the raw snapshot with the property the getter just read. */
static void batt_res_snapshot(struct battery_chg_dev *bcdev,
			      struct psy_state *pst,
			      enum power_supply_property prop, s64 now)
{
	struct batt_res_state *r = &bcdev->res;

	switch (prop) {
	case POWER_SUPPLY_PROP_CAPACITY:
		r->raw_cap = bcdev->last_capacity_query_ns ?
			     bcdev->cached_capacity : pst->prop[BATT_CAPACITY];
		r->cap_ns = now;
		break;
	case POWER_SUPPLY_PROP_TEMP:
		r->raw_temp = pst->prop[BATT_TEMP];
		r->temp_ns = now;
		break;
	case POWER_SUPPLY_PROP_HEALTH:
		r->raw_health = pst->prop[BATT_HEALTH];
		r->health_ns = now;
		break;
	case POWER_SUPPLY_PROP_VOLTAGE_NOW:
		r->raw_uv = pst->prop[BATT_VOLT_NOW];
		r->uv_ns = now;
		break;
	case POWER_SUPPLY_PROP_CURRENT_NOW:
		r->raw_i = pst->prop[BATT_CURR_NOW];
		r->i_ns = now;
		break;
	case POWER_SUPPLY_PROP_CHARGE_COUNTER:
		r->raw_cc = pst->prop[BATT_CHG_COUNTER];
		r->cc_ns = now;
		break;
	case POWER_SUPPLY_PROP_CHARGE_FULL:
		r->raw_full = pst->prop[BATT_CHG_FULL];
		r->full_ns = now;
		break;
	default:
		break;
	}
}

/*
 * Classify from freshly read raw values only. Both tuples are exact, so a real
 * 15 % pack (real charge_full, drifting temperature) cannot match, and a real
 * COLD needs live voltage and counter so a dead gauge is not held.
 */
static int batt_res_classify(struct battery_chg_dev *bcdev)
{
	struct batt_res_state *r = &bcdev->res;
	s64 now = ktime_get_boottime_ns();

	if (!batt_res_fresh(r->cap_ns, now) ||
	    !batt_res_fresh(r->uv_ns, now) ||
	    !batt_res_fresh(r->temp_ns, now) ||
	    !batt_res_fresh(r->full_ns, now))
		return BATT_RES_NONE;

	if (r->raw_cap == 1500 && r->raw_uv == SOC_PLACEHOLDER_UV &&
	    r->raw_temp == 5000 &&
	    (r->raw_full == SOC_PLACEHOLDER_FULL ||
	     r->raw_full == SOC_PLACEHOLDER_COUNTER))
		return BATT_RES_PLACEHOLDER;

	if (!batt_res_fresh(r->health_ns, now) ||
	    !batt_res_fresh(r->i_ns, now) ||
	    !batt_res_fresh(r->cc_ns, now))
		return BATT_RES_NONE;

	if (r->raw_health == POWER_SUPPLY_HEALTH_COLD &&
	    r->raw_temp == 2500 && r->raw_i == 0 &&
	    r->raw_uv > 3600000 && r->raw_uv != SOC_PLACEHOLDER_UV &&
	    r->raw_cc > 100000)
		return BATT_RES_COLD;

	return BATT_RES_NONE;
}

/* Replace a faulted value with the last good one for a bounded window. */
static void batt_res_hold(struct battery_chg_dev *bcdev,
			  enum power_supply_property prop, int *val)
{
	struct batt_res_state *r = &bcdev->res;
	s64 elapsed = ktime_get_boottime_ns() - r->episode_ns;

	if (r->kind == BATT_RES_NONE)
		return;

	switch (prop) {
	case POWER_SUPPLY_PROP_CAPACITY:
		/* Capacity stays live during a Cold episode; only the fixed
		 * placeholder percentage is worth holding. */
		if (r->kind != BATT_RES_PLACEHOLDER && r->raw_cap != 1500)
			break;
		if (!r->have_cap || elapsed > BATT_RES_CAP_HOLD_NS)
			break;
		*val = r->good_cap;
		r->holds++;
		break;
	case POWER_SUPPLY_PROP_VOLTAGE_NOW:
		if (r->raw_uv != SOC_PLACEHOLDER_UV)
			break;
		if (!r->have_uv || elapsed > BATT_RES_CAP_HOLD_NS)
			break;
		*val = r->good_uv;
		r->holds++;
		break;
	case POWER_SUPPLY_PROP_TEMP:
		/*
		 * Hold only a reading that is lower than the last good one.
		 * The placeholder 50.0 degC is above a real pack temperature,
		 * so it is published unchanged. This can report a higher value
		 * than the ADSP currently gives, but never a lower one, and it
		 * never invents a temperature.
		 */
		if (!r->have_temp || elapsed > BATT_RES_TEMP_HOLD_NS)
			break;
		if (r->raw_temp >= r->good_temp)
			break;
		*val = DIV_ROUND_CLOSEST(r->good_temp, 10);
		r->holds++;
		break;
	case POWER_SUPPLY_PROP_HEALTH:
		/* Never mask a real over-temperature report. */
		if (!r->have_health || elapsed > BATT_RES_TEMP_HOLD_NS)
			break;
		if (r->raw_health != POWER_SUPPLY_HEALTH_COLD &&
		    r->raw_health != POWER_SUPPLY_HEALTH_WARM)
			break;
		if (r->raw_health == r->good_health)
			break;
		*val = r->good_health;
		r->holds++;
		break;
	default:
		break;
	}
}

/* Remember a clean value as the next hold candidate. */
static void batt_res_store_good(struct battery_chg_dev *bcdev,
				enum power_supply_property prop, int val)
{
	struct batt_res_state *r = &bcdev->res;

	switch (prop) {
	case POWER_SUPPLY_PROP_CAPACITY:
		if (val < 0 || val > 100)
			return;
		r->good_cap = val;
		r->have_cap = true;
		break;
	case POWER_SUPPLY_PROP_VOLTAGE_NOW:
		if (r->raw_uv < 3000000 || r->raw_uv > 4500000)
			return;
		r->good_uv = val;
		r->have_uv = true;
		break;
	case POWER_SUPPLY_PROP_TEMP:
		/* Never let the placeholder become a hold candidate. */
		if (r->raw_temp == 5000 || r->raw_temp > 10000)
			return;
		r->good_temp = r->raw_temp;
		r->have_temp = true;
		break;
	case POWER_SUPPLY_PROP_HEALTH:
		if (val == POWER_SUPPLY_HEALTH_OVERHEAT ||
		    val == POWER_SUPPLY_HEALTH_HOT ||
		    val == POWER_SUPPLY_HEALTH_UNKNOWN)
			return;
		r->good_health = val;
		r->have_health = true;
		break;
	default:
		break;
	}
}

/*
 * Recovery is read-only. The only writes this driver has are plain
 * request/response calls with no reset semantics, so re-issuing them cannot be
 * shown to restart a stuck ADSP state, and re-writing a current limit could
 * look like overriding a firmware derate. Re-read three properties instead.
 */
static void batt_res_probe(struct battery_chg_dev *bcdev,
			   struct psy_state *pst, s64 now)
{
	struct batt_res_state *r = &bcdev->res;

	if (r->probes >= BATT_RES_PROBE_MAX)
		return;
	if (r->last_probe_ns && now - r->last_probe_ns < BATT_RES_PROBE_NS)
		return;

	r->last_probe_ns = now;
	r->probes++;
	r->recoveries++;

	if (read_property_id(bcdev, pst, BATT_CAPACITY) >= 0) {
		r->raw_cap = pst->prop[BATT_CAPACITY];
		r->cap_ns = ktime_get_boottime_ns();
	}
	if (read_property_id(bcdev, pst, BATT_TEMP) >= 0) {
		r->raw_temp = pst->prop[BATT_TEMP];
		r->temp_ns = ktime_get_boottime_ns();
	}
	if (read_property_id(bcdev, pst, BATT_HEALTH) >= 0) {
		r->raw_health = pst->prop[BATT_HEALTH];
		r->health_ns = ktime_get_boottime_ns();
	}

	pr_info_ratelimited("qti_battery_charger: battery resilience probe %d/%d: cap=%u temp=%u health=%u\n",
			    r->probes, BATT_RES_PROBE_MAX, r->raw_cap,
			    r->raw_temp, r->raw_health);
}

static void batt_res_apply(struct battery_chg_dev *bcdev,
			   struct psy_state *pst,
			   enum power_supply_property prop, int *val)
{
	struct batt_res_state *r = &bcdev->res;
	s64 now = ktime_get_boottime_ns();
	u64 holds = r->holds;
	int kind;

	batt_res_snapshot(bcdev, pst, prop, now);
	kind = batt_res_classify(bcdev);

	if (kind != BATT_RES_NONE) {
		if (r->kind == BATT_RES_NONE) {
			r->kind = kind;
			r->clean = 0;
			r->episode_ns = now;
			r->last_fault_ns = now;
			r->probes = 0;
			r->last_probe_ns = 0;
			r->faults++;
			pr_info("qti_battery_charger: battery resilience: %s episode (cap=%u uv=%u full=%u temp=%u health=%u i=%d cc=%u)\n",
				batt_res_kind_name(kind), r->raw_cap, r->raw_uv,
				r->raw_full, r->raw_temp, r->raw_health,
				r->raw_i, r->raw_cc);
		}
		r->clean = 0;
	} else if (r->kind != BATT_RES_NONE) {
		/* Require two clean evaluations so one stale property cannot
		 * end an episode early. */
		if (++r->clean >= 2) {
			pr_info("qti_battery_charger: battery resilience: %s episode cleared after %lld ms (probes=%d)\n",
				batt_res_kind_name(r->kind),
				ktime_to_ms(now - r->episode_ns), r->probes);
			r->kind = BATT_RES_NONE;
			r->clean = 0;
		}
	}

	batt_res_hold(bcdev, prop, val);

	if (r->holds == holds && r->kind == BATT_RES_NONE)
		batt_res_store_good(bcdev, prop, *val);

	if (r->kind != BATT_RES_NONE)
		batt_res_probe(bcdev, pst, now);
}

static ssize_t batt_resilience_show(struct class *c,
				    struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						     battery_class);
	struct batt_res_state *r = &bcdev->res;
	s64 now = ktime_get_boottime_ns();
	s64 elapsed_ms = r->kind != BATT_RES_NONE ?
			 ktime_to_ms(now - r->episode_ns) : 0;
	s64 cap_left = r->kind != BATT_RES_NONE ?
		       max_t(s64, ktime_to_ms(BATT_RES_CAP_HOLD_NS) -
			     elapsed_ms, 0) : 0;
	s64 temp_left = r->kind != BATT_RES_NONE ?
			max_t(s64, ktime_to_ms(BATT_RES_TEMP_HOLD_NS) -
			      elapsed_ms, 0) : 0;

	return scnprintf(buf, PAGE_SIZE,
		"kind=%s faults=%llu holds=%llu recoveries=%llu kicks=%llu\n"
		"last_fault_ms=%lld last_err_ms=%lld last_err_opcode=%d last_err_prop=%d last_err_rc=%d\n"
		"raw cap=%u uv=%u full=%u temp=%u health=%u i=%d cc=%u\n"
		"held cap=%d uv=%d temp=%d health=%d\n"
		"cap_hold_ms=%lld temp_hold_ms=%lld auth_forward=%d\n",
		batt_res_kind_name(r->kind), r->faults, r->holds,
		r->recoveries, r->kicks,
		r->last_fault_ns ? ktime_to_ms(r->last_fault_ns) : 0,
		r->last_err_ns ? ktime_to_ms(r->last_err_ns) : 0,
		r->last_err_opcode, r->last_err_prop, r->last_err_rc,
		r->raw_cap, r->raw_uv, r->raw_full, r->raw_temp,
		r->raw_health, r->raw_i, r->raw_cc,
		r->have_cap ? r->good_cap : -1,
		r->have_uv ? r->good_uv : -1,
		r->have_temp ? r->good_temp : -1,
		r->have_health ? r->good_health : -1,
		cap_left, temp_left, forward_authentic ? 1 : 0);
}
static CLASS_ATTR_RO(batt_resilience);

/*
 * kick: write 1 to re-apply, once, the two limits this driver already owns,
 * with the exact values it last wrote. It never writes authentic, never
 * changes the thermal level and never writes a value above the current one.
 *   - FCC: __battery_psy_set_charge_current(last_fcc_ua), which re-pushes the
 *     current thermal-level index. Skipped (no write) when no FCC was ever
 *     configured, and skipped while the ADSP reports a non-normal health so a
 *     firmware derate is not overridden.
 *   - USB ICL: usb_psy_set_icl(usb_icl_ua), byte-identical to the last value.
 *     The helper itself refuses (no write, -EINVAL) unless the adapter is SDP
 *     or PD; usb_icl_ua == 0 is skipped as well.
 */
static ssize_t kick_store(struct class *c,
			  struct class_attribute *attr,
			  const char *buf, size_t count)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						     battery_class);
	struct batt_res_state *r = &bcdev->res;
	s64 now = ktime_get_boottime_ns();
	bool val;
	int rc_fcc, rc_icl;

	if (kstrtobool(buf, &val))
		return -EINVAL;
	if (!val)
		return -EINVAL;

	if (r->last_kick_ns && now - r->last_kick_ns < BATT_RES_KICK_NS)
		return -EAGAIN;

	r->last_kick_ns = now;
	r->kicks++;

	if (!bcdev->last_fcc_ua)
		rc_fcc = -EINVAL;
	else if (!r->health_ns || now - r->health_ns > BATT_RES_RAW_TTL_NS ||
		 (r->raw_health != POWER_SUPPLY_HEALTH_GOOD &&
		  r->raw_health != POWER_SUPPLY_HEALTH_UNKNOWN))
		rc_fcc = -EAGAIN;
	else
		rc_fcc = __battery_psy_set_charge_current(bcdev,
							  bcdev->last_fcc_ua);

	if (!bcdev->usb_icl_ua)
		rc_icl = -EINVAL;
	else
		rc_icl = usb_psy_set_icl(bcdev, USB_INPUT_CURR_LIMIT,
					 bcdev->usb_icl_ua);

	pr_info("qti_battery_charger: kick: fcc=%u uA rc=%d, icl=%u uA rc=%d\n",
		bcdev->last_fcc_ua, rc_fcc, bcdev->usb_icl_ua, rc_icl);

	return count;
}
static CLASS_ATTR_WO(kick);

static int battery_psy_get_prop(struct power_supply *psy,
		enum power_supply_property prop,
		union power_supply_propval *pval)
{
	struct battery_chg_dev *bcdev = power_supply_get_drvdata(psy);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_BATTERY];
	int prop_id, rc;

	pval->intval = -ENODATA;

	/*
	 * The prop id of TIME_TO_FULL_NOW and TIME_TO_FULL_AVG is same.
	 * So, map the prop id of TIME_TO_FULL_AVG for TIME_TO_FULL_NOW.
	 */
	if (prop == POWER_SUPPLY_PROP_TIME_TO_FULL_NOW)
		prop = POWER_SUPPLY_PROP_TIME_TO_FULL_AVG;

	prop_id = get_property_id(pst, prop);
	if (prop_id < 0)
		return prop_id;

	if (prop == POWER_SUPPLY_PROP_CAPACITY) {
		s64 now = ktime_get_boottime_ns();

		rc = 0;
		/* Rate-limit reading BATT_CAPACITY over GLINK (5s, 1s while starting) */
		if (!bcdev->last_capacity_query_ns ||
		    (now - bcdev->last_capacity_query_ns >= battery_soc_poll_ns(bcdev))) {
			rc = read_property_id(bcdev, pst, prop_id);
			if (rc >= 0) {
				bcdev->last_capacity_query_ns = now;
				bcdev->cached_capacity = pst->prop[prop_id];
			} else if (bcdev->last_capacity_query_ns) {
				bcdev->last_capacity_query_ns = now;
				rc = 0;
			}
		}
	} else {
		rc = read_property_id(bcdev, pst, prop_id);
	}
	if (rc < 0)
		return rc;

	switch (prop) {
	case POWER_SUPPLY_PROP_MODEL_NAME:
		pval->strval = pst->model;
		break;
	case POWER_SUPPLY_PROP_CAPACITY:
#if defined(CONFIG_BQ_FUEL_GAUGE)
		pval->intval = (bcdev->last_capacity_query_ns ? bcdev->cached_capacity : pst->prop[prop_id]) / 100;
#else
		pval->intval = DIV_ROUND_CLOSEST(bcdev->last_capacity_query_ns ? bcdev->cached_capacity : pst->prop[prop_id], 100);
#endif
		pval->intval = battery_soc_from_charge_counter(bcdev, pst,
						      pval->intval);
		/*if (IS_ENABLED(CONFIG_QTI_PMIC_GLINK_CLIENT_DEBUG) &&
		   (bcdev->fake_soc >= 0 && bcdev->fake_soc <= 100))
			pval->intval = bcdev->fake_soc;*/
		if(bcdev->fake_soc >= 0 && bcdev->fake_soc <= 100)
			pval->intval = bcdev->fake_soc;

#ifdef CONFIG_QTI_BATTERY_TAOYAO_STOCK
		pval->intval = taoyao_power_save_soc(pval->intval);
#endif

		break;
	case POWER_SUPPLY_PROP_TEMP:
#if defined(CONFIG_BQ_FUEL_GAUGE)
		pval->intval = pst->prop[prop_id];
		pval->intval = pval->intval / 10;
#else
		pval->intval = DIV_ROUND_CLOSEST((int)pst->prop[prop_id], 10);
#endif
		break;
	case POWER_SUPPLY_PROP_CHARGE_CONTROL_LIMIT:
		pval->intval = bcdev->curr_thermal_level;
		break;
	case POWER_SUPPLY_PROP_CHARGE_CONTROL_LIMIT_MAX:
		pval->intval = bcdev->num_thermal_levels;
		break;
#ifdef CONFIG_BQ_FUEL_GAUGE
	case POWER_SUPPLY_PROP_TIME_TO_FULL_AVG:
		/* Firmware reports minutes; power_supply and Android use seconds. */
		pval->intval = min_t(u64, (u64)pst->prop[prop_id] * 60, 65535);
		break;
#endif
	case POWER_SUPPLY_PROP_CHARGE_FULL:
		if (pst->prop[prop_id] > 0)
			bcdev->cached_charge_full = pst->prop[prop_id];
		pval->intval = pst->prop[prop_id];
		break;
	default:
		pval->intval = pst->prop[prop_id];
		break;
	}

	/* MODEL_NAME carries a string; never touch pval->intval for it. */
	if (prop != POWER_SUPPLY_PROP_MODEL_NAME)
		batt_res_apply(bcdev, pst, prop, &pval->intval);

	return rc;
}

static int battery_psy_set_prop(struct power_supply *psy,
		enum power_supply_property prop,
		const union power_supply_propval *pval)
{
	struct battery_chg_dev *bcdev = power_supply_get_drvdata(psy);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_BATTERY];
	int prop_id = 0;

	switch (prop) {
	case POWER_SUPPLY_PROP_CHARGE_CONTROL_LIMIT:
		return battery_psy_set_charge_current(bcdev, pval->intval);
	case POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT:
		prop_id = get_property_id(pst, prop);
		return battery_psy_set_fcc(bcdev, prop_id, pval->intval);
		break;
	default:
		return -EINVAL;
	}
}

static int battery_psy_prop_is_writeable(struct power_supply *psy,
		enum power_supply_property prop)
{
	switch (prop) {
	case POWER_SUPPLY_PROP_CHARGE_CONTROL_LIMIT:
	case POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT:
		return 1;
	default:
		break;
	}

	return 0;
}

static enum power_supply_property battery_props[] = {
	POWER_SUPPLY_PROP_STATUS,
	POWER_SUPPLY_PROP_HEALTH,
	POWER_SUPPLY_PROP_PRESENT,
	POWER_SUPPLY_PROP_CHARGE_TYPE,
	POWER_SUPPLY_PROP_CAPACITY,
	POWER_SUPPLY_PROP_VOLTAGE_OCV,
	POWER_SUPPLY_PROP_VOLTAGE_NOW,
	POWER_SUPPLY_PROP_VOLTAGE_MAX,
	POWER_SUPPLY_PROP_CURRENT_NOW,
	POWER_SUPPLY_PROP_CHARGE_CONTROL_LIMIT,
	POWER_SUPPLY_PROP_CHARGE_CONTROL_LIMIT_MAX,
	POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT,
	POWER_SUPPLY_PROP_TEMP,
	POWER_SUPPLY_PROP_TECHNOLOGY,
	POWER_SUPPLY_PROP_CHARGE_COUNTER,
	POWER_SUPPLY_PROP_CYCLE_COUNT,
	POWER_SUPPLY_PROP_CHARGE_FULL_DESIGN,
	POWER_SUPPLY_PROP_CHARGE_FULL,
	POWER_SUPPLY_PROP_MODEL_NAME,
	POWER_SUPPLY_PROP_TIME_TO_FULL_AVG,
	POWER_SUPPLY_PROP_TIME_TO_FULL_NOW,
	POWER_SUPPLY_PROP_TIME_TO_EMPTY_AVG,
	POWER_SUPPLY_PROP_POWER_NOW,
	POWER_SUPPLY_PROP_POWER_AVG,
};

static const struct power_supply_desc batt_psy_desc = {
	.name			= "battery",
#if defined(CONFIG_BQ_FUEL_GAUGE)
	.no_thermal		= true,
#endif
	.type			= POWER_SUPPLY_TYPE_BATTERY,
	.properties		= battery_props,
	.num_properties		= ARRAY_SIZE(battery_props),
	.get_property		= battery_psy_get_prop,
	.set_property		= battery_psy_set_prop,
	.property_is_writeable	= battery_psy_prop_is_writeable,
};

#if defined(CONFIG_BQ_FUEL_GAUGE)
static int power_supply_read_temp(struct thermal_zone_device *tzd,
		int *temp)
{
	struct power_supply *psy;
	struct battery_chg_dev *bcdev = NULL;
	struct psy_state *pst = NULL;
	int rc = 0, batt_temp;
	static int last_temp;
	ktime_t time_now;
	static ktime_t last_read_time;
	s64 delta;

	WARN_ON(tzd == NULL);
	psy = tzd->devdata;
	bcdev = power_supply_get_drvdata(psy);
	pst = &bcdev->psy_list[PSY_TYPE_XM];

	time_now = ktime_get();
	delta = ktime_ms_delta(time_now, last_read_time);
	if (last_read_time && delta < 5000) {
		batt_temp = last_temp;
	} else {
		rc = read_property_id(bcdev, pst, XM_PROP_THERMAL_TEMP);
		if (rc < 0) {
			if (!last_read_time)
				return rc;
			batt_temp = last_temp;
		} else {
			batt_temp = (s32)pst->prop[XM_PROP_THERMAL_TEMP];
			last_temp = batt_temp;
			last_read_time = time_now;
		}
	}

	*temp = batt_temp * 1000;
	pr_debug("batt_thermal temp:%d ,delta:%lld blank_state=%d chg_type=%s tl:=%d  ffc:=%d, pd_verifed:=%d\n",
		batt_temp, delta, bcdev->blank_state,
		get_usb_type_name(pst->prop[XM_PROP_REAL_TYPE]),
		bcdev->curr_thermal_level, pst->prop[XM_PROP_FASTCHGMODE], pst->prop[XM_PROP_PD_VERIFED]);
	return 0;
}

static struct thermal_zone_device_ops psy_tzd_ops = {
	.get_temp = power_supply_read_temp,
};
#endif

static int battery_chg_init_psy(struct battery_chg_dev *bcdev)
{
	struct power_supply_config psy_cfg = {};
	int rc;
	struct power_supply *psy;

	psy_cfg.drv_data = bcdev;
	psy_cfg.of_node = bcdev->dev->of_node;
	bcdev->psy_list[PSY_TYPE_BATTERY].psy =
		devm_power_supply_register(bcdev->dev, &batt_psy_desc,
						&psy_cfg);
	if (IS_ERR(bcdev->psy_list[PSY_TYPE_BATTERY].psy)) {
		rc = PTR_ERR(bcdev->psy_list[PSY_TYPE_BATTERY].psy);
		pr_err("Failed to register battery power supply, rc=%d\n", rc);
		return rc;
	}

	psy = bcdev->psy_list[PSY_TYPE_BATTERY].psy;
#if defined(CONFIG_BQ_FUEL_GAUGE)
	psy->tzd = thermal_zone_device_register(psy->desc->name,
					0, 0, psy, &psy_tzd_ops, NULL, 0, 0);
	if (IS_ERR(psy->tzd))
		pr_warn("Failed to register battery thermal zone, rc=%ld\n",
			PTR_ERR(psy->tzd));
#endif

	bcdev->psy_list[PSY_TYPE_USB].psy =
		devm_power_supply_register(bcdev->dev, &usb_psy_desc, &psy_cfg);
	if (IS_ERR(bcdev->psy_list[PSY_TYPE_USB].psy)) {
		rc = PTR_ERR(bcdev->psy_list[PSY_TYPE_USB].psy);
		pr_err("Failed to register USB power supply, rc=%d\n", rc);
		return rc;
	}

	bcdev->psy_list[PSY_TYPE_WLS].psy =
		devm_power_supply_register(bcdev->dev, &wls_psy_desc, &psy_cfg);
	if (IS_ERR(bcdev->psy_list[PSY_TYPE_WLS].psy)) {
		rc = PTR_ERR(bcdev->psy_list[PSY_TYPE_WLS].psy);
		pr_err("Failed to register wireless power supply, rc=%d\n", rc);
		return rc;
	}

	return 0;
}

static void battery_chg_subsys_up_work(struct work_struct *work)
{
	struct battery_chg_dev *bcdev = container_of(work,
					struct battery_chg_dev, subsys_up_work);
	int rc, retries;

	battery_chg_notify_enable(bcdev);

	/*
	 * Give some time after enabling notification so that USB adapter type
	 * information can be obtained properly which is essential for setting
	 * USB ICL.
	 */
	msleep(200);

	/*
	 * Initialize battery authentication immediately upon GLINK link establishment.
	 * Retry briefly if the ADSP fuel gauge service isn't accepting writes yet.
	 */
	if (!forward_authentic) {
		for (retries = 0; retries < 3; retries++) {
			rc = write_property_id(bcdev,
					       &bcdev->psy_list[PSY_TYPE_XM],
					       XM_PROP_AUTHENTIC, 1);
			if (rc >= 0)
				break;
			msleep(200);
		}
		if (rc < 0)
			pr_warn("qti_battery_charger: early authentic=1 write failed, rc=%d\n",
				rc);
	}

	/*
	 * Schedule boot_soc_work proactively at GLINK link-up so the driver
	 * starts verifying/unlocking the gauge and collecting boot samples before
	 * Android healthd/BatteryService polls POWER_SUPPLY_PROP_CAPACITY.
	 */
	if (bcdev->use_charge_counter_soc_calib &&
	    !bcdev->boot_stabilized && !delayed_work_pending(&bcdev->boot_soc_work))
		schedule_delayed_work(&bcdev->boot_soc_work, msecs_to_jiffies(1000));

	/*
	 * Query hardware max charge current after GLINK link-up if it reports a
	 * real microamp ceiling (>= 100 mA), updating the DT fallback used by
	 * charging_enabled / restrict_chg / restrict_cur.
	 */
	rc = read_property_id(bcdev, &bcdev->psy_list[PSY_TYPE_BATTERY],
			      BATT_CHG_CTRL_LIM_MAX);
	if (rc >= 0 &&
	    bcdev->psy_list[PSY_TYPE_BATTERY].prop[BATT_CHG_CTRL_LIM_MAX] >= 100000) {
		u32 max_fcc = bcdev->psy_list[PSY_TYPE_BATTERY].prop[BATT_CHG_CTRL_LIM_MAX];

		bcdev->thermal_fcc_ua = max_fcc;
		if (bcdev->thermal_levels)
			bcdev->thermal_levels[0] = max_fcc;
	}

	if (bcdev->last_fcc_ua || bcdev->restrict_chg_en) {
		u32 target_fcc = bcdev->restrict_chg_en ?
				 bcdev->restrict_fcc_ua : bcdev->last_fcc_ua;

		rc = __battery_psy_set_charge_current(bcdev, target_fcc);
		if (rc < 0)
			pr_err("Failed to set FCC (%u uA), rc=%d\n",
				target_fcc, rc);
	}

	if (bcdev->usb_icl_ua) {
		rc = usb_psy_set_icl(bcdev, USB_INPUT_CURR_LIMIT,
				bcdev->usb_icl_ua);
		if (rc < 0)
			pr_err("Failed to set ICL(%u uA), rc=%d\n",
				bcdev->usb_icl_ua, rc);
	}
}

static int wireless_fw_send_firmware(struct battery_chg_dev *bcdev,
					const struct firmware *fw)
{
	struct wireless_fw_push_buf_req msg = {};
	const u8 *ptr;
	u32 i, num_chunks, partial_chunk_size;
	int rc;

	num_chunks = fw->size / WLS_FW_BUF_SIZE;
	partial_chunk_size = fw->size % WLS_FW_BUF_SIZE;

	if (!num_chunks)
		return -EINVAL;

	pr_debug("Updating FW...\n");

	ptr = fw->data;
	msg.hdr.owner = MSG_OWNER_BC;
	msg.hdr.type = MSG_TYPE_REQ_RESP;
	msg.hdr.opcode = BC_WLS_FW_PUSH_BUF_REQ;

	for (i = 0; i < num_chunks; i++, ptr += WLS_FW_BUF_SIZE) {
		msg.fw_chunk_id = i + 1;
		memcpy(msg.buf, ptr, WLS_FW_BUF_SIZE);

		pr_debug("sending FW chunk %u\n", i + 1);
		rc = battery_chg_fw_write(bcdev, &msg, sizeof(msg));
		if (rc < 0)
			return rc;
	}

	if (partial_chunk_size) {
		msg.fw_chunk_id = i + 1;
		memset(msg.buf, 0, WLS_FW_BUF_SIZE);
		memcpy(msg.buf, ptr, partial_chunk_size);

		pr_debug("sending partial FW chunk %u\n", i + 1);
		rc = battery_chg_fw_write(bcdev, &msg, sizeof(msg));
		if (rc < 0)
			return rc;
	}

	return 0;
}

static int wireless_fw_check_for_update(struct battery_chg_dev *bcdev,
					u32 version, size_t size)
{
	struct wireless_fw_check_req req_msg = {};

	bcdev->wls_fw_update_reqd = false;

	req_msg.hdr.owner = MSG_OWNER_BC;
	req_msg.hdr.type = MSG_TYPE_REQ_RESP;
	req_msg.hdr.opcode = BC_WLS_FW_CHECK_UPDATE;
	req_msg.fw_version = version;
	req_msg.fw_size = size;
	req_msg.fw_crc = bcdev->wls_fw_crc;

	return battery_chg_write(bcdev, &req_msg, sizeof(req_msg));
}

#define IDT_FW_MAJOR_VER_OFFSET		0x94
#define IDT_FW_MINOR_VER_OFFSET		0x96
static int wireless_fw_update(struct battery_chg_dev *bcdev, bool force)
{
	const struct firmware *fw;
	struct psy_state *pst;
	u32 version;
	u16 maj_ver, min_ver;
	int rc;

	pm_stay_awake(bcdev->dev);

	/*
	 * Check for USB presence. If nothing is connected, check whether
	 * battery SOC is at least 50% before allowing FW update.
	 */
	pst = &bcdev->psy_list[PSY_TYPE_USB];
	rc = read_property_id(bcdev, pst, USB_ONLINE);
	if (rc < 0)
		goto out;

	if (!pst->prop[USB_ONLINE]) {
		pst = &bcdev->psy_list[PSY_TYPE_BATTERY];
		rc = read_property_id(bcdev, pst, BATT_CAPACITY);
		if (rc < 0)
			goto out;

		if ((pst->prop[BATT_CAPACITY] / 100) < 50) {
			pr_err("Battery SOC should be at least 50%% or connect charger\n");
			rc = -EINVAL;
			goto out;
		}
	}

	rc = firmware_request_nowarn(&fw, bcdev->wls_fw_name, bcdev->dev);
	if (rc) {
		pr_err("Couldn't get firmware rc=%d\n", rc);
		goto out;
	}

	if (!fw || !fw->data || !fw->size) {
		pr_err("Invalid firmware\n");
		rc = -EINVAL;
		goto release_fw;
	}

	if (fw->size < SZ_16K) {
		pr_err("Invalid firmware size %zu\n", fw->size);
		rc = -EINVAL;
		goto release_fw;
	}

	maj_ver = le16_to_cpu(*(__le16 *)(fw->data + IDT_FW_MAJOR_VER_OFFSET));
	min_ver = le16_to_cpu(*(__le16 *)(fw->data + IDT_FW_MINOR_VER_OFFSET));
	version = maj_ver << 16 | min_ver;

	if (force)
		version = UINT_MAX;

	pr_debug("FW size: %zu version: %#x\n", fw->size, version);

	rc = wireless_fw_check_for_update(bcdev, version, fw->size);
	if (rc < 0) {
		pr_err("Wireless FW update not needed, rc=%d\n", rc);
		goto release_fw;
	}

	if (!bcdev->wls_fw_update_reqd) {
		pr_warn("Wireless FW update not required\n");
		goto release_fw;
	}

	/* Wait for IDT to be setup by charger firmware */
	msleep(WLS_FW_PREPARE_TIME_MS);

	reinit_completion(&bcdev->fw_update_ack);
	rc = wireless_fw_send_firmware(bcdev, fw);
	if (rc < 0) {
		pr_err("Failed to send FW chunk, rc=%d\n", rc);
		goto release_fw;
	}

	rc = wait_for_completion_timeout(&bcdev->fw_update_ack,
				msecs_to_jiffies(WLS_FW_UPDATE_TIME_MS));
	if (!rc) {
		pr_err("Error, timed out updating firmware\n");
		rc = -ETIMEDOUT;
		goto release_fw;
	} else {
		rc = 0;
	}

	pr_info("Wireless FW update done\n");

release_fw:
	bcdev->wls_fw_crc = 0;
	release_firmware(fw);
out:
	pm_relax(bcdev->dev);

	return rc;
}

static ssize_t wireless_fw_crc_store(struct class *c,
					struct class_attribute *attr,
					const char *buf, size_t count)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	u16 val;

	if (kstrtou16(buf, 0, &val) || !val)
		return -EINVAL;

	bcdev->wls_fw_crc = val;

	return count;
}
static CLASS_ATTR_WO(wireless_fw_crc);

static ssize_t wireless_register_store(struct class *c,
					struct class_attribute *attr,
					const char *buf, size_t count)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	u32 val = 0;
	u8 reg_val;
	u16 reg_addr;
	ssize_t len;
	char *p, *token;
	char kbuf[50];
	int rc;

	pr_info("wireless_register_store: buf is %s\n", buf);

	len = min(count, sizeof(kbuf) - 1);
	memcpy(kbuf, buf, len);

	kbuf[len] = '\0';
	p = kbuf;

	token = strsep(&p, " ");
	if (!token)
		return -EINVAL;

	if (kstrtou16(token, 0, &reg_addr) || !reg_addr)
		return -EINVAL;

	if (kstrtou8(p, 0, &reg_val))
		return -EINVAL;

	val = reg_val | (reg_addr << 8);

	rc = write_property_id(bcdev, &bcdev->psy_list[PSY_TYPE_WLS],
				WLS_REGISTER, val);
	if (rc < 0)
		return rc;

	return count;
}
static CLASS_ATTR_WO(wireless_register);

static ssize_t wireless_fw_version_show(struct class *c,
					struct class_attribute *attr,
					char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct wireless_fw_get_version_req req_msg = {};
	int rc;

	req_msg.hdr.owner = MSG_OWNER_BC;
	req_msg.hdr.type = MSG_TYPE_REQ_RESP;
	req_msg.hdr.opcode = BC_WLS_FW_GET_VERSION;

	rc = battery_chg_write(bcdev, &req_msg, sizeof(req_msg));
	if (rc < 0) {
		pr_err("Failed to get FW version rc=%d\n", rc);
		return rc;
	}

	return scnprintf(buf, PAGE_SIZE, "%#x\n", bcdev->wls_fw_version);
}
static CLASS_ATTR_RO(wireless_fw_version);

static ssize_t wireless_fw_force_update_store(struct class *c,
					struct class_attribute *attr,
					const char *buf, size_t count)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	bool val;
	int rc;

	if (kstrtobool(buf, &val) || !val)
		return -EINVAL;

	rc = wireless_fw_update(bcdev, true);
	if (rc < 0)
		return rc;

	return count;
}
static CLASS_ATTR_WO(wireless_fw_force_update);

static ssize_t wireless_fw_update_store(struct class *c,
					struct class_attribute *attr,
					const char *buf, size_t count)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	bool val;
	int rc;

	if (kstrtobool(buf, &val) || !val)
		return -EINVAL;

	rc = wireless_fw_update(bcdev, false);
	if (rc < 0)
		return rc;

	return count;
}
static CLASS_ATTR_WO(wireless_fw_update);

static ssize_t usb_typec_compliant_show(struct class *c,
				struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_USB];
	int rc;

	rc = read_property_id(bcdev, pst, USB_TYPEC_COMPLIANT);
	if (rc < 0)
		return rc;

	return scnprintf(buf, PAGE_SIZE, "%d\n",
			(int)pst->prop[USB_TYPEC_COMPLIANT]);
}
static CLASS_ATTR_RO(usb_typec_compliant);

static ssize_t usb_real_type_show(struct class *c,
				struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_USB];
	int rc;

	rc = read_property_id(bcdev, pst, USB_REAL_TYPE);
	if (rc < 0)
		return rc;

	return scnprintf(buf, PAGE_SIZE, "%s\n",
			get_usb_type_name(pst->prop[USB_REAL_TYPE]));
}
static CLASS_ATTR_RO(usb_real_type);

static ssize_t restrict_cur_store(struct class *c, struct class_attribute *attr,
				const char *buf, size_t count)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	int rc;
	u32 fcc_ua, prev_fcc_ua;

	if (kstrtou32(buf, 0, &fcc_ua) || fcc_ua > bcdev->thermal_fcc_ua)
		return -EINVAL;

	prev_fcc_ua = bcdev->restrict_fcc_ua;
	bcdev->restrict_fcc_ua = fcc_ua;
	if (bcdev->restrict_chg_en) {
		rc = __battery_psy_set_charge_current(bcdev, fcc_ua);
		if (rc < 0) {
			bcdev->restrict_fcc_ua = prev_fcc_ua;
			return rc;
		}
	}

	return count;
}

static ssize_t restrict_cur_show(struct class *c, struct class_attribute *attr,
				char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);

	return scnprintf(buf, PAGE_SIZE, "%u\n", bcdev->restrict_fcc_ua);
}
static CLASS_ATTR_RW(restrict_cur);

static ssize_t restrict_chg_store(struct class *c, struct class_attribute *attr,
				const char *buf, size_t count)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	int rc;
	bool val, prev;

	if (kstrtobool(buf, &val))
		return -EINVAL;

	prev = bcdev->restrict_chg_en;
	bcdev->restrict_chg_en = val;
	rc = __battery_psy_set_charge_current(bcdev, bcdev->restrict_chg_en ?
			bcdev->restrict_fcc_ua : bcdev->thermal_fcc_ua);
	if (rc < 0) {
		bcdev->restrict_chg_en = prev;
		return rc;
	}

	return count;
}

static ssize_t restrict_chg_show(struct class *c, struct class_attribute *attr,
				char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);

	return scnprintf(buf, PAGE_SIZE, "%d\n", bcdev->restrict_chg_en);
}
static CLASS_ATTR_RW(restrict_chg);

static ssize_t fake_soc_store(struct class *c, struct class_attribute *attr,
				const char *buf, size_t count)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_BATTERY];
	int val;

	if (kstrtoint(buf, 0, &val))
		return -EINVAL;

	bcdev->fake_soc = val;
	pr_debug("Set fake soc to %d\n", val);

	/*if (IS_ENABLED(CONFIG_QTI_PMIC_GLINK_CLIENT_DEBUG) && pst->psy)
		power_supply_changed(pst->psy);*/
	if(pst->psy)
		power_supply_changed(pst->psy);

	return count;
}

static ssize_t fake_soc_show(struct class *c, struct class_attribute *attr,
				char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);

	return scnprintf(buf, PAGE_SIZE, "%d\n", bcdev->fake_soc);
}
static CLASS_ATTR_RW(fake_soc);

static ssize_t wireless_boost_en_store(struct class *c,
					struct class_attribute *attr,
					const char *buf, size_t count)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	int rc;
	bool val;

	if (kstrtobool(buf, &val))
		return -EINVAL;

	rc = write_property_id(bcdev, &bcdev->psy_list[PSY_TYPE_WLS],
				WLS_BOOST_EN, val);
	if (rc < 0)
		return rc;

	return count;
}

static ssize_t wireless_boost_en_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_WLS];
	int rc;

	rc = read_property_id(bcdev, pst, WLS_BOOST_EN);
	if (rc < 0)
		return rc;

	return scnprintf(buf, PAGE_SIZE, "%d\n", pst->prop[WLS_BOOST_EN]);
}
static CLASS_ATTR_RW(wireless_boost_en);

static ssize_t wireless_input_curr_store(struct class *c,
					struct class_attribute *attr,
					const char *buf, size_t count)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	int rc;
	u32 val;

	if (kstrtou32(buf, 0, &val))
		return -EINVAL;

	rc = write_property_id(bcdev, &bcdev->psy_list[PSY_TYPE_WLS],
				WLS_INPUT_CURR, val);
	if (rc < 0)
		return rc;

	return count;
}

static ssize_t wireless_input_curr_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_WLS];
	int rc;

	rc = read_property_id(bcdev, pst, WLS_INPUT_CURR);
	if (rc < 0)
		return rc;

	return scnprintf(buf, PAGE_SIZE, "%d\n", pst->prop[WLS_INPUT_CURR]);
}
static CLASS_ATTR_RW(wireless_input_curr);


#if defined(CONFIG_MI_WIRELESS)
static ssize_t wireless_chip_fw_store(struct class *c,
					struct class_attribute *attr,
					const char *buf, size_t count)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
							battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_WLS];
	int rc;
	u32 val;

	if (kstrtouint( buf, 10, &val))
			return -EINVAL;

	rc = update_wls_fw_version(bcdev, pst, WLS_FW_VER, val);
	if (rc < 0)
		return rc;

	return count;
}

static ssize_t wireless_chip_fw_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_WLS];
	int rc;

	rc = show_wls_fw_property_id(bcdev, pst, WLS_FW_VER);
	//rc = read_property_id(bcdev, pst, WLS_FW_VER);
	if (rc < 0)
		return rc;

	return scnprintf(buf, PAGE_SIZE, "%s\n", pst->version);
}
static CLASS_ATTR_RW(wireless_chip_fw);
#endif

static ssize_t moisture_detection_en_store(struct class *c,
					struct class_attribute *attr,
					const char *buf, size_t count)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	int rc;
	bool val;

	if (kstrtobool(buf, &val))
		return -EINVAL;

	rc = write_property_id(bcdev, &bcdev->psy_list[PSY_TYPE_USB],
				USB_MOISTURE_DET_EN, val);
	if (rc < 0)
		return rc;

	return count;
}

static ssize_t moisture_detection_en_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_USB];
	int rc;

	rc = read_property_id(bcdev, pst, USB_MOISTURE_DET_EN);
	if (rc < 0)
		return rc;

	return scnprintf(buf, PAGE_SIZE, "%d\n",
			pst->prop[USB_MOISTURE_DET_EN]);
}
static CLASS_ATTR_RW(moisture_detection_en);

static ssize_t moisture_detection_status_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_USB];
	int rc;

	rc = read_property_id(bcdev, pst, USB_MOISTURE_DET_STS);
	if (rc < 0)
		return rc;

	return scnprintf(buf, PAGE_SIZE, "%d\n",
			pst->prop[USB_MOISTURE_DET_STS]);
}
static CLASS_ATTR_RO(moisture_detection_status);

static ssize_t resistance_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_BATTERY];
	int rc;

	rc = read_property_id(bcdev, pst, BATT_RESISTANCE);
	if (rc < 0)
		return rc;

	return scnprintf(buf, PAGE_SIZE, "%u\n", pst->prop[BATT_RESISTANCE]);
}
static CLASS_ATTR_RO(resistance);

static ssize_t soh_show(struct class *c, struct class_attribute *attr,
			char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_BATTERY];
	int rc;

	rc = read_property_id(bcdev, pst, BATT_SOH);
	if (rc < 0)
		return rc;

	return scnprintf(buf, PAGE_SIZE, "%d\n", pst->prop[BATT_SOH]);
}
static CLASS_ATTR_RO(soh);

static ssize_t ship_mode_en_store(struct class *c, struct class_attribute *attr,
				const char *buf, size_t count)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct battery_charger_ship_mode_req_msg msg = { { 0 } };
	int rc =0;

	if (kstrtobool(buf, &bcdev->ship_mode_en))
		return -EINVAL;

	msg.hdr.owner = MSG_OWNER_BC;
	msg.hdr.type = MSG_TYPE_REQ_RESP;
	msg.hdr.opcode = BC_SHIP_MODE_REQ_SET;
	msg.ship_mode_type = SHIP_MODE_PMIC;
	rc = battery_chg_write(bcdev, &msg, sizeof(msg));
	if (rc < 0)
		pr_err("Failed to write ship mode: %d\n", rc);

	return count;
}

static ssize_t ship_mode_en_show(struct class *c, struct class_attribute *attr,
				char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);

	return scnprintf(buf, PAGE_SIZE, "%d\n", bcdev->ship_mode_en);
}
static CLASS_ATTR_RW(ship_mode_en);

static ssize_t charging_enabled_store(struct class *c,
				      struct class_attribute *attr,
				      const char *buf, size_t count)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	int rc;
	bool val, prev_en;
	u32 prev_fcc;

	if (kstrtobool(buf, &val))
		return -EINVAL;

	prev_en = bcdev->restrict_chg_en;
	prev_fcc = bcdev->restrict_fcc_ua;

	if (val) {
		/*
		 * Enable charging, i.e. clear the restriction before writing
		 * so __battery_psy_set_charge_current() does not clamp to 0.
		 */
		bcdev->restrict_fcc_ua = bcdev->thermal_fcc_ua;
		bcdev->restrict_chg_en = 0;
		rc = __battery_psy_set_charge_current(bcdev,
				bcdev->thermal_fcc_ua);
	} else {
		/*
		 * Disable charging, i.e. set the restricted current to zero
		 * and set the restriction boolean flag.
		 */
		bcdev->restrict_fcc_ua = 0;
		bcdev->restrict_chg_en = 1;
		rc = __battery_psy_set_charge_current(bcdev, 0 /* 0 uA */);
	}
	if (rc < 0) {
		bcdev->restrict_fcc_ua = prev_fcc;
		bcdev->restrict_chg_en = prev_en;
		return rc;
	}

	return count;
}

static ssize_t charging_enabled_show(struct class *c,
				     struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	bool val = !bcdev->restrict_chg_en && bcdev->restrict_fcc_ua;

	return scnprintf(buf, PAGE_SIZE, "%d\n", val);
}
static CLASS_ATTR_RW(charging_enabled);

/*
static struct attribute *battery_class_attrs[] = {
	&class_attr_soh.attr,
	&class_attr_resistance.attr,
	&class_attr_moisture_detection_status.attr,
	&class_attr_moisture_detection_en.attr,
	&class_attr_wireless_boost_en.attr,
	&class_attr_fake_soc.attr,
	&class_attr_wireless_fw_update.attr,
	&class_attr_wireless_fw_force_update.attr,
	&class_attr_wireless_fw_version.attr,
	&class_attr_wireless_fw_crc.attr,
	&class_attr_ship_mode_en.attr,
	&class_attr_restrict_chg.attr,
	&class_attr_restrict_cur.attr,
	&class_attr_usb_real_type.attr,
	&class_attr_usb_typec_compliant.attr,
	&class_attr_charging_enabled.attr,
	NULL,
};
ATTRIBUTE_GROUPS(battery_class);
*/

static ssize_t real_type_show(struct class *c, struct class_attribute *attr,
			char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;

	rc = read_property_id(bcdev, pst, XM_PROP_REAL_TYPE);
	if (rc < 0)
		return rc;

	/* sanity check to avoid real_type value above maxium 13(USB_FLOAT) to cause kernel crash */
	if (pst->prop[XM_PROP_REAL_TYPE] > 13)
		pst->prop[XM_PROP_REAL_TYPE] = 0;

	return scnprintf(buf, PAGE_SIZE, "%s\n", power_supply_usb_type_text[pst->prop[XM_PROP_REAL_TYPE]]);
}
static CLASS_ATTR_RO(real_type);

static ssize_t resistance_id_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;

	rc = read_property_id(bcdev, pst, XM_PROP_RESISTANCE_ID);
	if (rc < 0)
		return rc;

	return scnprintf(buf, PAGE_SIZE, "%u\n", pst->prop[XM_PROP_RESISTANCE_ID]);
}
static CLASS_ATTR_RO(resistance_id);

static ssize_t verify_digest_store(struct class *c,
					struct class_attribute *attr,
					const char *buf, size_t count)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	u8 random[BATTERY_DIGEST_LEN] = {0};
	char kbuf[2 * BATTERY_DIGEST_LEN + 1] = {0};
	size_t len;
	unsigned int converted;
	int rc;

	/* Stock 1S drops the final character; 2S consumes up to 64. */
	len = count;
	if (!bcdev->support_2s_charging && len)
		len--;
	len = min_t(size_t, len, sizeof(kbuf) - 1);
	memcpy(kbuf, buf, len);
	StringToHex(kbuf, random, &converted);
	rc = write_verify_digest_prop_id(bcdev, &bcdev->psy_list[PSY_TYPE_XM],
					 XM_PROP_VERIFY_DIGEST, random);
	if (rc < 0)
		return rc;

	return count;
}

static ssize_t verify_digest_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;
	u8 digest_buf[4];
	int i;
	int len;

	rc = read_verify_digest_property_id(bcdev, pst, XM_PROP_VERIFY_DIGEST);
	if (rc < 0)
		return rc;

	buf[0] = '\0';
	for (i = 0; i < BATTERY_DIGEST_LEN; i++) {
		memset(digest_buf, 0, sizeof(digest_buf));
		snprintf(digest_buf, sizeof(digest_buf) - 1, "%02x", bcdev->digest[i]);
		strlcat(buf, digest_buf, BATTERY_DIGEST_LEN * 2 + 1);
	}
	len = strlen(buf);
	buf[len] = '\0';
	pr_err("verify_digest_show :%s \n", buf);
	return strlen(buf) + 1;
}
static CLASS_ATTR_RW(verify_digest);

static ssize_t verify_slave_flag_store(struct class *c,
					struct class_attribute *attr,
					const char *buf, size_t count)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	bool val;

	if (kstrtobool(buf, &val))
		return -EINVAL;

	bcdev->slave_fg_verify_flag = val;
	pr_err("verify_digest_flag :%d \n", val);

	return count;
}

static ssize_t verify_slave_flag_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);

	return scnprintf(buf, PAGE_SIZE, "%u\n", bcdev->slave_fg_verify_flag);
}
static CLASS_ATTR_RW(verify_slave_flag);

#if defined(CONFIG_MI_WIRELESS)
static ssize_t wls_bin_store(struct class *c,
			struct class_attribute *attr,
			const char *buf, size_t count)
{

	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
				battery_class);
	int rc, retry, tmp_serial;
	static u16 total_length = 0;
	static u8 serial_number = 0;
	static u8 fw_area = 0;
	int i;

	pr_err("buf:%s, count:%d\n", buf, count);
	if( strncmp("length:", buf, 7 ) == 0 ) {
		if (kstrtou16( buf+7, 10, &total_length))
		      return -EINVAL;
		serial_number = 0;
		pr_err("total_length:%d, serial_number:%d\n", total_length, serial_number);
	} else if( strncmp("area:", buf, 5 ) == 0 ) {
		if (kstrtou8( buf+5, 10, &fw_area))
		      return -EINVAL;
		pr_err("area:%d\n", fw_area);
	}else {
		for(i=0; i < count; ++i )
		      pr_err("wls_bin_data[%d]=%x\n",serial_number*MAX_STR_LEN+i,buf[i]);

		for( tmp_serial=0;
			(tmp_serial<(count+MAX_STR_LEN-1)/MAX_STR_LEN) && (serial_number<(total_length+MAX_STR_LEN-1)/MAX_STR_LEN);
			++tmp_serial,++serial_number)
		{
			for(retry = 0; retry < 3; ++retry )
			{
				rc = write_wls_bin_prop_id(bcdev, &bcdev->psy_list[PSY_TYPE_XM],
							XM_PROP_WLS_BIN,
							total_length,
							serial_number,
							fw_area,
							(u8 *)buf+tmp_serial*MAX_STR_LEN);
				pr_err("total_length:%d, serial_number:%d, retry:%d\n", total_length, serial_number, retry);
				if (rc == 0)
				      break;
			}
		}
	}
	return count;
}
static CLASS_ATTR_WO(wls_bin);
#endif

static int battery_chg_ship_mode(struct notifier_block *nb, unsigned long code,
		void *unused)
{
	struct battery_charger_ship_mode_req_msg msg = { { 0 } };
	struct battery_chg_dev *bcdev = container_of(nb, struct battery_chg_dev,
						     reboot_notifier);
	int rc;

	if (!bcdev->ship_mode_en)
		return NOTIFY_DONE;

	msg.hdr.owner = MSG_OWNER_BC;
	msg.hdr.type = MSG_TYPE_REQ_RESP;
	msg.hdr.opcode = BC_SHIP_MODE_REQ_SET;
	msg.ship_mode_type = SHIP_MODE_PMIC;

	if (code == SYS_POWER_OFF) {
		rc = battery_chg_write(bcdev, &msg, sizeof(msg));
		if (rc < 0)
			pr_emerg("Failed to write ship mode: %d\n", rc);
	}

	return NOTIFY_DONE;
}

static void battery_chg_cancel_all_works(struct battery_chg_dev *bcdev)
{
	cancel_delayed_work_sync(&bcdev->boot_soc_work);
	cancel_delayed_work_sync(&bcdev->charger_debug_info_print_work);
	cancel_delayed_work_sync(&bcdev->xm_prop_change_work);
	cancel_work_sync(&bcdev->usb_type_work);
	cancel_work_sync(&bcdev->fb_notifier_work);
	cancel_work_sync(&bcdev->subsys_up_work);
}

static int battery_chg_shutdown(struct notifier_block *nb, unsigned long code,
		void *unused)
{
	struct battery_charger_shutdown_req_msg msg = { { 0 } };
	struct battery_chg_dev *bcdev = container_of(nb, struct battery_chg_dev,
						     shutdown_notifier);
	int rc;

	cancel_delayed_work_sync(&bcdev->boot_soc_work);

	msg.hdr.owner = MSG_OWNER_BC;
	msg.hdr.type = MSG_TYPE_REQ_RESP;
	msg.hdr.opcode = BC_SHUTDOWN_REQ_SET;

	if (code == SYS_POWER_OFF || code == SYS_RESTART) {
		battery_chg_cancel_all_works(bcdev);
		pr_err("start adsp shutdown\n");
		rc = battery_chg_write(bcdev, &msg, sizeof(msg));
		if (rc < 0)
			pr_emerg("Failed to write shutdown req: %d\n", rc);
	}

	return NOTIFY_DONE;
}

static ssize_t connector_temp_store(struct class *c,
					struct class_attribute *attr,
					const char *buf, size_t count)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	int rc;
	int val;

	if (kstrtoint(buf, 10, &val))
		return -EINVAL;

	rc = write_property_id(bcdev, &bcdev->psy_list[PSY_TYPE_XM],
				XM_PROP_CONNECTOR_TEMP, val);
	if (rc < 0)
		return rc;

	return count;
}

static ssize_t connector_temp_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;

	rc = read_property_id(bcdev, pst, XM_PROP_CONNECTOR_TEMP);
	if (rc < 0)
		return rc;

#ifdef CONFIG_QTI_BATTERY_TAOYAO_STOCK
	return scnprintf(buf, PAGE_SIZE, "%d\n", (s32)pst->prop[XM_PROP_CONNECTOR_TEMP]);
#else
	return scnprintf(buf, PAGE_SIZE, "%u\n", pst->prop[XM_PROP_CONNECTOR_TEMP]);
#endif
}
static CLASS_ATTR_RW(connector_temp);

static ssize_t authentic_store(struct class *c,
					struct class_attribute *attr,
					const char *buf, size_t count)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	int rc;
	bool val;

	if (kstrtobool(buf, &val))
		return -EINVAL;

	/*
	 * Third-party and replacement batteries may not implement the proprietary
	 * Xiaomi challenge-response HMAC digest. In that case, vendor batterysecret
	 * daemon writes 0 here when HMAC verification fails.
	 * NEVER forward a de-authentication (0) to the ADSP, which drops the
	 * fuel gauge into fail-safe (0mAh / 1% SOC). Always ensure the gauge
	 * remains authentic=1 so that no userspace patch or module is required.
	 */
	if (!val && !forward_authentic)
		pr_warn_ratelimited("authentic_store: userspace requested authentic=0, forcing 1 to prevent ADSP fail-safe lock\n");
	else
		pr_info("authentic_store: %d\n", val);

	rc = write_property_id(bcdev, &bcdev->psy_list[PSY_TYPE_XM],
				XM_PROP_AUTHENTIC,
				forward_authentic ? val : 1);
	if (rc < 0)
		return rc;

	return count;
}

static ssize_t authentic_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;

	rc = read_property_id(bcdev, pst, XM_PROP_AUTHENTIC);
	if (rc < 0)
		return rc;

	pr_err("authentic_show: %d\n", pst->prop[XM_PROP_AUTHENTIC]);
	return scnprintf(buf, PAGE_SIZE, "%u\n", pst->prop[XM_PROP_AUTHENTIC]);
}
static CLASS_ATTR_RW(authentic);

static ssize_t chip_ok_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;

	rc = read_property_id(bcdev, pst, XM_PROP_CHIP_OK);
	if (rc < 0)
		return rc;

	return scnprintf(buf, PAGE_SIZE, "%u\n", pst->prop[XM_PROP_CHIP_OK]);
}
static CLASS_ATTR_RO(chip_ok);

#if defined(CONFIG_DUAL_FUEL_GAUGE)
static ssize_t slave_chip_ok_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;

	rc = read_property_id(bcdev, pst, XM_PROP_SLAVE_CHIP_OK);
	if (rc < 0)
		return rc;

	return scnprintf(buf, PAGE_SIZE, "%u\n", pst->prop[XM_PROP_SLAVE_CHIP_OK]);
}
static CLASS_ATTR_RO(slave_chip_ok);

static ssize_t slave_authentic_store(struct class *c,
					struct class_attribute *attr,
					const char *buf, size_t count)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	int rc;
	bool val;

	if (kstrtobool(buf, &val))
		return -EINVAL;

	if (!val)
		pr_warn_ratelimited("slave_authentic_store: userspace requested slave_authentic=0, forcing 1\n");
	else
		pr_info("slave_authentic_store: %d\n", val);

	rc = write_property_id(bcdev, &bcdev->psy_list[PSY_TYPE_XM],
				XM_PROP_SLAVE_AUTHENTIC, 1);
	if (rc < 0)
		return rc;

	return count;
}

static ssize_t slave_authentic_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;

	rc = read_property_id(bcdev, pst, XM_PROP_SLAVE_AUTHENTIC);
	if (rc < 0)
		return rc;

	return scnprintf(buf, PAGE_SIZE, "%u\n", pst->prop[XM_PROP_SLAVE_AUTHENTIC]);
}
static CLASS_ATTR_RW(slave_authentic);

static ssize_t fg1_vol_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;

	rc = read_property_id(bcdev, pst, XM_PROP_FG1_VOL);
	if (rc < 0)
		return rc;

	return scnprintf(buf, PAGE_SIZE, "%u\n", pst->prop[XM_PROP_FG1_VOL]);
}
static CLASS_ATTR_RO(fg1_vol);

static ssize_t fg1_soc_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;

	rc = read_property_id(bcdev, pst, XM_PROP_FG1_SOC);
	if (rc < 0)
		return rc;

	return scnprintf(buf, PAGE_SIZE, "%u\n", pst->prop[XM_PROP_FG1_SOC]);
}
static CLASS_ATTR_RO(fg1_soc);

static ssize_t fg1_temp_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;

	rc = read_property_id(bcdev, pst, XM_PROP_FG1_TEMP);
	if (rc < 0)
		return rc;

	return scnprintf(buf, PAGE_SIZE, "%d\n", pst->prop[XM_PROP_FG1_TEMP]);
}
static CLASS_ATTR_RO(fg1_temp);

static ssize_t fg1_ibatt_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;

	rc = read_property_id(bcdev, pst, XM_PROP_FG1_IBATT);
	if (rc < 0)
		return rc;

	return scnprintf(buf, PAGE_SIZE, "%d\n", pst->prop[XM_PROP_FG1_IBATT]);
}
static CLASS_ATTR_RO(fg1_ibatt);

static ssize_t fg2_vol_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;

	rc = read_property_id(bcdev, pst, XM_PROP_FG2_VOL);
	if (rc < 0)
		return rc;

	return scnprintf(buf, PAGE_SIZE, "%u\n", pst->prop[XM_PROP_FG2_VOL]);
}
static CLASS_ATTR_RO(fg2_vol);

static ssize_t fg2_soc_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;

	rc = read_property_id(bcdev, pst, XM_PROP_FG2_SOC);
	if (rc < 0)
		return rc;

	return scnprintf(buf, PAGE_SIZE, "%u\n", pst->prop[XM_PROP_FG2_SOC]);
}
static CLASS_ATTR_RO(fg2_soc);

static ssize_t fg2_temp_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;

	rc = read_property_id(bcdev, pst, XM_PROP_FG2_TEMP);
	if (rc < 0)
		return rc;

	return scnprintf(buf, PAGE_SIZE, "%d\n", pst->prop[XM_PROP_FG2_TEMP]);
}
static CLASS_ATTR_RO(fg2_temp);

static ssize_t fg2_ibatt_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;

	rc = read_property_id(bcdev, pst, XM_PROP_FG2_IBATT);
	if (rc < 0)
		return rc;

	return scnprintf(buf, PAGE_SIZE, "%d\n", pst->prop[XM_PROP_FG2_IBATT]);
}
static CLASS_ATTR_RO(fg2_ibatt);

static ssize_t fg2_qmax_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;

	rc = read_property_id(bcdev, pst, XM_PROP_FG2_QMAX);
	if (rc < 0)
		return rc;

	return scnprintf(buf, PAGE_SIZE, "%d\n", pst->prop[XM_PROP_FG2_QMAX]);
}
static CLASS_ATTR_RO(fg2_qmax);

static ssize_t fg2_rm_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;

	rc = read_property_id(bcdev, pst, XM_PROP_FG2_RM);
	if (rc < 0)
		return rc;

	return scnprintf(buf, PAGE_SIZE, "%d\n", pst->prop[XM_PROP_FG2_RM]);
}
static CLASS_ATTR_RO(fg2_rm);

static ssize_t fg2_fcc_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;

	rc = read_property_id(bcdev, pst, XM_PROP_FG2_FCC);
	if (rc < 0)
		return rc;

	return scnprintf(buf, PAGE_SIZE, "%d\n", pst->prop[XM_PROP_FG2_FCC]);
}
static CLASS_ATTR_RO(fg2_fcc);

static ssize_t fg2_soh_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;

	rc = read_property_id(bcdev, pst, XM_PROP_FG2_SOH);
	if (rc < 0)
		return rc;

	return scnprintf(buf, PAGE_SIZE, "%d\n", pst->prop[XM_PROP_FG2_SOH]);
}
static CLASS_ATTR_RO(fg2_soh);

static ssize_t fg2_fcc_soh_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;

	rc = read_property_id(bcdev, pst, XM_PROP_FG2_FCC_SOH);
	if (rc < 0)
		return rc;

	return scnprintf(buf, PAGE_SIZE, "%d\n", pst->prop[XM_PROP_FG2_FCC_SOH]);
}
static CLASS_ATTR_RO(fg2_fcc_soh);

static ssize_t fg2_cycle_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;

	rc = read_property_id(bcdev, pst, XM_PROP_FG2_CYCLE);
	if (rc < 0)
		return rc;

	return scnprintf(buf, PAGE_SIZE, "%d\n", pst->prop[XM_PROP_FG2_CYCLE]);
}
static CLASS_ATTR_RO(fg2_cycle);

static ssize_t fg2_fastcharge_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;

	rc = read_property_id(bcdev, pst, XM_PROP_FG2_FAST_CHARGE);
	if (rc < 0)
		return rc;

	return scnprintf(buf, PAGE_SIZE, "%d\n", pst->prop[XM_PROP_FG2_FAST_CHARGE]);
}
static CLASS_ATTR_RO(fg2_fastcharge);

static ssize_t fg2_current_max_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;

	rc = read_property_id(bcdev, pst, XM_PROP_FG2_CURRENT_MAX);
	if (rc < 0)
		return rc;

	return scnprintf(buf, PAGE_SIZE, "%d\n", pst->prop[XM_PROP_FG2_CURRENT_MAX]);
}
static CLASS_ATTR_RO(fg2_current_max);

static ssize_t fg2_vol_max_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;

	rc = read_property_id(bcdev, pst, XM_PROP_FG2_VOL_MAX);
	if (rc < 0)
		return rc;

	return scnprintf(buf, PAGE_SIZE, "%d\n", pst->prop[XM_PROP_FG2_VOL_MAX]);
}
static CLASS_ATTR_RO(fg2_vol_max);

static ssize_t fg2_tsim_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;

	rc = read_property_id(bcdev, pst, XM_PROP_FG2_TSIM);
	if (rc < 0)
		return rc;

	return scnprintf(buf, PAGE_SIZE, "%d\n", pst->prop[XM_PROP_FG2_TSIM]);
}
static CLASS_ATTR_RO(fg2_tsim);

static ssize_t fg2_tambient_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;

	rc = read_property_id(bcdev, pst, XM_PROP_FG2_TAMBIENT);
	if (rc < 0)
		return rc;

	return scnprintf(buf, PAGE_SIZE, "%d\n", pst->prop[XM_PROP_FG2_TAMBIENT]);
}
static CLASS_ATTR_RO(fg2_tambient);

static ssize_t fg2_tremq_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;

	rc = read_property_id(bcdev, pst, XM_PROP_FG2_TREMQ);
	if (rc < 0)
		return rc;

	return scnprintf(buf, PAGE_SIZE, "%d\n", pst->prop[XM_PROP_FG2_TREMQ]);
}
static CLASS_ATTR_RO(fg2_tremq);

static ssize_t fg2_tfullq_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;

	rc = read_property_id(bcdev, pst, XM_PROP_FG2_TFULLQ);
	if (rc < 0)
		return rc;

	return scnprintf(buf, PAGE_SIZE, "%d\n", pst->prop[XM_PROP_FG2_TFULLQ]);
}
static CLASS_ATTR_RO(fg2_tfullq);

static ssize_t is_old_hw_store(struct class *c,
					struct class_attribute *attr,
					const char *buf, size_t count)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	int rc;
	bool val;

	if (kstrtobool(buf, &val))
		return -EINVAL;

	rc = write_property_id(bcdev, &bcdev->psy_list[PSY_TYPE_XM],
				XM_PROP_IS_OLD_HW, val);
	if (rc < 0)
		return rc;

	return count;
}

static ssize_t is_old_hw_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;

	rc = read_property_id(bcdev, pst, XM_PROP_IS_OLD_HW);
	if (rc < 0)
		return rc;

	return scnprintf(buf, PAGE_SIZE, "%u\n", pst->prop[XM_PROP_IS_OLD_HW]);
}
static CLASS_ATTR_RW(is_old_hw);
#endif

static ssize_t vbus_disable_store(struct class *c,
					struct class_attribute *attr,
					const char *buf, size_t count)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	int rc;
	int val;

	if (kstrtoint(buf, 10, &val))
		return -EINVAL;

	rc = write_property_id(bcdev, &bcdev->psy_list[PSY_TYPE_XM],
				XM_PROP_VBUS_DISABLE, val);
	if (rc < 0)
		return rc;

	return count;
}

static ssize_t vbus_disable_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;

	rc = read_property_id(bcdev, pst, XM_PROP_VBUS_DISABLE);
	if (rc < 0)
		return rc;

	return scnprintf(buf, PAGE_SIZE, "%u\n", pst->prop[XM_PROP_VBUS_DISABLE]);
}
static CLASS_ATTR_RW(vbus_disable);


static ssize_t cc_orientation_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;

	rc = read_property_id(bcdev, pst, XM_PROP_CC_ORIENTATION);
	if (rc < 0)
		return rc;

	return scnprintf(buf, PAGE_SIZE, "%u\n", pst->prop[XM_PROP_CC_ORIENTATION]);
}
static CLASS_ATTR_RO(cc_orientation);

static ssize_t slave_batt_present_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;

	rc = read_property_id(bcdev, pst, XM_PROP_SLAVE_BATT_PRESENT);
	if (rc < 0)
		return rc;

	return scnprintf(buf, PAGE_SIZE, "%u\n", pst->prop[XM_PROP_SLAVE_BATT_PRESENT]);
}
static CLASS_ATTR_RO(slave_batt_present);

#if defined(CONFIG_BQ2597X)
static ssize_t bq2597x_chip_ok_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;

	rc = read_property_id(bcdev, pst, XM_PROP_BQ2597X_CHIP_OK);
	if (rc < 0)
		return rc;

	return scnprintf(buf, PAGE_SIZE, "%u\n", pst->prop[XM_PROP_BQ2597X_CHIP_OK]);
}
static CLASS_ATTR_RO(bq2597x_chip_ok);

static ssize_t bq2597x_slave_chip_ok_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;

	rc = read_property_id(bcdev, pst, XM_PROP_BQ2597X_SLAVE_CHIP_OK);
	if (rc < 0)
		return rc;

	return scnprintf(buf, PAGE_SIZE, "%u\n", pst->prop[XM_PROP_BQ2597X_SLAVE_CHIP_OK]);
}
static CLASS_ATTR_RO(bq2597x_slave_chip_ok);

static ssize_t bq2597x_bus_current_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;

	rc = read_property_id(bcdev, pst, XM_PROP_BQ2597X_BUS_CURRENT);
	if (rc < 0)
		return rc;

	return scnprintf(buf, PAGE_SIZE, "%u\n", pst->prop[XM_PROP_BQ2597X_BUS_CURRENT]);
}
static CLASS_ATTR_RO(bq2597x_bus_current);

static ssize_t bq2597x_slave_bus_current_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;

	rc = read_property_id(bcdev, pst, XM_PROP_BQ2597X_SLAVE_BUS_CURRENT);
	if (rc < 0)
		return rc;

	return scnprintf(buf, PAGE_SIZE, "%u\n", pst->prop[XM_PROP_BQ2597X_SLAVE_BUS_CURRENT]);
}
static CLASS_ATTR_RO(bq2597x_slave_bus_current);

static ssize_t bq2597x_bus_delta_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;

	rc = read_property_id(bcdev, pst, XM_PROP_BQ2597X_BUS_DELTA);
	if (rc < 0)
		return rc;

	return scnprintf(buf, PAGE_SIZE, "%u\n", pst->prop[XM_PROP_BQ2597X_BUS_DELTA]);
}
static CLASS_ATTR_RO(bq2597x_bus_delta);

static ssize_t bq2597x_bus_voltage_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;

	rc = read_property_id(bcdev, pst, XM_PROP_BQ2597X_BUS_VOLTAGE);
	if (rc < 0)
		return rc;

	return scnprintf(buf, PAGE_SIZE, "%u\n", pst->prop[XM_PROP_BQ2597X_BUS_VOLTAGE]);
}
static CLASS_ATTR_RO(bq2597x_bus_voltage);

static ssize_t bq2597x_battery_present_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;

	rc = read_property_id(bcdev, pst, XM_PROP_BQ2597X_BATTERY_PRESENT);
	if (rc < 0)
		return rc;

	return scnprintf(buf, PAGE_SIZE, "%u\n", pst->prop[XM_PROP_BQ2597X_BATTERY_PRESENT]);
}
static CLASS_ATTR_RO(bq2597x_battery_present);

static ssize_t bq2597x_slave_battery_present_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;

	rc = read_property_id(bcdev, pst, XM_PROP_BQ2597X_SLAVE_BATTERY_PRESENT);
	if (rc < 0)
		return rc;

	return scnprintf(buf, PAGE_SIZE, "%u\n", pst->prop[XM_PROP_BQ2597X_SLAVE_BATTERY_PRESENT]);
}
static CLASS_ATTR_RO(bq2597x_slave_battery_present);
static ssize_t bq2597x_battery_voltage_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;

	rc = read_property_id(bcdev, pst, XM_PROP_BQ2597X_BATTERY_VOLTAGE);
	if (rc < 0)
		return rc;

	return scnprintf(buf, PAGE_SIZE, "%u\n", pst->prop[XM_PROP_BQ2597X_BATTERY_VOLTAGE]);
}
static CLASS_ATTR_RO(bq2597x_battery_voltage);

static ssize_t cool_mode_store(struct class *c,
					struct class_attribute *attr,
					const char *buf, size_t count)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	int rc;
	int val;

	if (kstrtoint(buf, 10, &val))
		return -EINVAL;

	rc = write_property_id(bcdev, &bcdev->psy_list[PSY_TYPE_XM],
				XM_PROP_COOL_MODE, val);
	if (rc < 0)
		return rc;

	return count;
}

static ssize_t cool_mode_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;

	rc = read_property_id(bcdev, pst, XM_PROP_COOL_MODE);
	if (rc < 0)
		return rc;

	return scnprintf(buf, PAGE_SIZE, "%u\n", pst->prop[XM_PROP_COOL_MODE]);
}
static CLASS_ATTR_RW(cool_mode);
#endif

static ssize_t bt_transfer_start_store(struct class *c,
					struct class_attribute *attr,
					const char *buf, size_t count)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	int rc = 0;
	int val;

	if (kstrtoint(buf, 10, &val))
		return -EINVAL;

	pr_err("transfer_start_store %d build: 0x%x\n", val, bcdev->hw_version_build);
	switch (bcdev->hw_version_build){
		case 0x110001:
		case 0x10001:
		case 0x120000:
		case 0x20000:
		case 0x120005:
		case 0x120001:
		case 0x20001:
		case 0x90002:
			rc = write_property_id(bcdev, &bcdev->psy_list[PSY_TYPE_XM],
				XM_PROP_BT_TRANSFER_START, val);
			break;
		default:
			break;
	}

	return rc < 0 ? rc : count;
}

static ssize_t bt_transfer_start_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;


	rc = read_property_id(bcdev, pst, XM_PROP_BT_TRANSFER_START);
	if (rc < 0)
		return rc;
	pr_err("transfer_start_show %d\n", pst->prop[XM_PROP_BT_TRANSFER_START]);
	return scnprintf(buf, PAGE_SIZE, "%u\n", pst->prop[XM_PROP_BT_TRANSFER_START]);
}
static CLASS_ATTR_RW(bt_transfer_start);

static ssize_t master_smb1396_online_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;

	rc = read_property_id(bcdev, pst, XM_PROP_MASTER_SMB1396_ONLINE);
	if (rc < 0)
		return rc;

	return scnprintf(buf, PAGE_SIZE, "%u\n", pst->prop[XM_PROP_MASTER_SMB1396_ONLINE]);
}
static CLASS_ATTR_RO(master_smb1396_online);

static ssize_t master_smb1396_iin_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;

	rc = read_property_id(bcdev, pst, XM_PROP_MASTER_SMB1396_IIN);
	if (rc < 0)
		return rc;

	return scnprintf(buf, PAGE_SIZE, "%u\n", pst->prop[XM_PROP_MASTER_SMB1396_IIN]);
}
static CLASS_ATTR_RO(master_smb1396_iin);


static ssize_t slave_smb1396_online_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;

	rc = read_property_id(bcdev, pst, XM_PROP_SLAVE_SMB1396_ONLINE);
	if (rc < 0)
		return rc;

	return scnprintf(buf, PAGE_SIZE, "%u\n", pst->prop[XM_PROP_SLAVE_SMB1396_ONLINE]);
}
static CLASS_ATTR_RO(slave_smb1396_online);

static ssize_t slave_smb1396_iin_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;

	rc = read_property_id(bcdev, pst, XM_PROP_SLAVE_SMB1396_IIN);
	if (rc < 0)
		return rc;

	return scnprintf(buf, PAGE_SIZE, "%u\n", pst->prop[XM_PROP_SLAVE_SMB1396_IIN]);
}
static CLASS_ATTR_RO(slave_smb1396_iin);

static ssize_t smb_iin_diff_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;

	rc = read_property_id(bcdev, pst, XM_PROP_SMB_IIN_DIFF);
	if (rc < 0)
		return rc;

	return scnprintf(buf, PAGE_SIZE, "%u\n", pst->prop[XM_PROP_SMB_IIN_DIFF]);
}
static CLASS_ATTR_RO(smb_iin_diff);

static ssize_t soc_decimal_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;

	rc = read_property_id(bcdev, pst, XM_PROP_SOC_DECIMAL);
	if (rc < 0)
		return rc;

	return scnprintf(buf, PAGE_SIZE, "%u", pst->prop[XM_PROP_SOC_DECIMAL]);
}
static CLASS_ATTR_RO(soc_decimal);

static ssize_t soc_decimal_rate_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;

	rc = read_property_id(bcdev, pst, XM_PROP_SOC_DECIMAL_RATE);
	if (rc < 0)
		return rc;

	return scnprintf(buf, PAGE_SIZE, "%u", pst->prop[XM_PROP_SOC_DECIMAL_RATE]);
}
static CLASS_ATTR_RO(soc_decimal_rate);

static ssize_t shutdown_delay_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;

	rc = read_property_id(bcdev, pst, XM_PROP_SHUTDOWN_DELAY);
	if (rc < 0)
		return rc;

	if (!bcdev->shutdown_delay_en)
		pst->prop[XM_PROP_SHUTDOWN_DELAY] = 0;

	return scnprintf(buf, PAGE_SIZE, "%u", pst->prop[XM_PROP_SHUTDOWN_DELAY]);
}

static ssize_t shutdown_delay_store(struct class *c,
					struct class_attribute *attr,
					const char *buf, size_t count)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	int val;

	if (kstrtoint(buf, 10, &val))
		return -EINVAL;

	bcdev->shutdown_delay_en = val;
	pr_err("use contral shutdown delay featue enable= %d\n", bcdev->shutdown_delay_en);

	return count;
}

static CLASS_ATTR_RW(shutdown_delay);

#if defined(CONFIG_MI_WIRELESS)
static ssize_t tx_mac_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;
	u64 value = 0;

	rc = read_property_id(bcdev, pst, XM_PROP_TX_MACL);
	if (rc < 0)
		return rc;

	rc = read_property_id(bcdev, pst, XM_PROP_TX_MACH);
	if (rc < 0)
		return rc;
	value = pst->prop[XM_PROP_TX_MACH];
	value = (value << 32) + pst->prop[XM_PROP_TX_MACL];

	return scnprintf(buf, PAGE_SIZE, "%llx", value);
}
static CLASS_ATTR_RO(tx_mac);

static ssize_t rx_cr_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;
	u64 value = 0;
	rc = read_property_id(bcdev, pst, XM_PROP_RX_CRL);
	if (rc < 0)
		return rc;

	rc = read_property_id(bcdev, pst, XM_PROP_RX_CRH);
	if (rc < 0)
		return rc;
	value = pst->prop[XM_PROP_RX_CRH];
	value = (value << 32) + pst->prop[XM_PROP_RX_CRL];

	return scnprintf(buf, PAGE_SIZE, "%llx", value);
}
static CLASS_ATTR_RO(rx_cr);

static ssize_t rx_cep_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;

	rc = read_property_id(bcdev, pst, XM_PROP_RX_CEP);
	if (rc < 0)
		return rc;

	return scnprintf(buf, PAGE_SIZE, "%x", pst->prop[XM_PROP_RX_CEP]);
}
static CLASS_ATTR_RO(rx_cep);

static ssize_t bt_state_store(struct class *c,
					struct class_attribute *attr,
					const char *buf, size_t count)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	int rc;
	int val;

	if (kstrtoint(buf, 10, &val))
		return -EINVAL;

	rc = write_property_id(bcdev, &bcdev->psy_list[PSY_TYPE_XM],
				XM_PROP_BT_STATE, val);
	if (rc < 0)
		return rc;

	return count;
}

static ssize_t bt_state_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;

	rc = read_property_id(bcdev, pst, XM_PROP_BT_STATE);
	if (rc < 0)
		return rc;

	return scnprintf(buf, PAGE_SIZE, "%u", pst->prop[XM_PROP_BT_STATE]);
}
static CLASS_ATTR_RW(bt_state);
#endif

static ssize_t voter_debug_store(struct class *c,
					struct class_attribute *attr,
					const char *buf, size_t count)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	int rc;
	int val;

	if (kstrtoint(buf, 10, &val))
		return -EINVAL;

	rc = write_property_id(bcdev, &bcdev->psy_list[PSY_TYPE_XM],
				XM_PROP_VOTER_DEBUG, val);
	if (rc < 0)
		return rc;

	return count;
}

static ssize_t voter_debug_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;

	rc = read_property_id(bcdev, pst, XM_PROP_VOTER_DEBUG);
	if (rc < 0)
		return rc;

	return scnprintf(buf, PAGE_SIZE, "%u", pst->prop[XM_PROP_VOTER_DEBUG]);
}
static CLASS_ATTR_RW(voter_debug);

static ssize_t wlscharge_control_limit_store(struct class *c,
					struct class_attribute *attr,
					const char *buf, size_t count)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	int rc;
	int val;

	if (!bcdev->support_wireless_charge)
		return -EINVAL;

	if (kstrtoint(buf, 10, &val))
		return -EINVAL;

	pr_err("set thermal-level: %d num_thermal_levels: %d \n", val, bcdev->num_thermal_levels);

	if (bcdev->num_thermal_levels <= 0) {
		pr_err("Incorrect num_thermal_levels\n");
		return -EINVAL;
	}

	if (val < 0 || val >= bcdev->num_thermal_levels)
		return -EINVAL;

	rc = write_property_id(bcdev, &bcdev->psy_list[PSY_TYPE_XM],
				XM_PROP_WLSCHARGE_CONTROL_LIMIT, val);
	if (rc < 0)
		return rc;

	return count;
}

static ssize_t wlscharge_control_limit_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;

	if (!bcdev->support_wireless_charge)
		return -EINVAL;

	rc = read_property_id(bcdev, pst, XM_PROP_WLSCHARGE_CONTROL_LIMIT);
	if (rc < 0)
		return rc;

	return scnprintf(buf, PAGE_SIZE, "%u", pst->prop[XM_PROP_WLSCHARGE_CONTROL_LIMIT]);
}
static CLASS_ATTR_RW(wlscharge_control_limit);

#if defined(CONFIG_MI_WIRELESS)
static ssize_t reverse_chg_mode_store(struct class *c,
					struct class_attribute *attr,
					const char *buf, size_t count)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	int rc;
	int val;

	if (kstrtoint(buf, 10, &val))
		return -EINVAL;

	rc = write_property_id(bcdev, &bcdev->psy_list[PSY_TYPE_XM],
				XM_PROP_REVERSE_CHG_MODE, val);
	if (rc < 0)
		return rc;
	return count;
}

static ssize_t reverse_chg_mode_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;

	rc = read_property_id(bcdev, pst, XM_PROP_REVERSE_CHG_MODE);
	if (rc < 0)
		goto out;

	if (bcdev->reverse_chg_flag != pst->prop[XM_PROP_REVERSE_CHG_MODE]) {
		if (pst->prop[XM_PROP_REVERSE_CHG_MODE]) {
			pm_stay_awake(bcdev->dev);
			dev_info(bcdev->dev, "reverse chg add lock\n");
		}
		else {
			pm_relax(bcdev->dev);
			dev_info(bcdev->dev, "reverse chg release lock\n");
		}
		bcdev->reverse_chg_flag = pst->prop[XM_PROP_REVERSE_CHG_MODE];
	}

	return scnprintf(buf, PAGE_SIZE, "%u", pst->prop[XM_PROP_REVERSE_CHG_MODE]);

out:
	dev_err(bcdev->dev, "read reverse chg mode error\n");
	bcdev->reverse_chg_flag = 0;
	pm_relax(bcdev->dev);
	return rc;
}
static CLASS_ATTR_RW(reverse_chg_mode);

static ssize_t wls_tx_speed_store(struct class *c,
					struct class_attribute *attr,
					const char *buf, size_t count)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	int rc;
	int val;
	if (kstrtoint(buf, 10, &val))
		return -EINVAL;
	rc = write_property_id(bcdev, &bcdev->psy_list[PSY_TYPE_XM],
				XM_PROP_WLS_TX_SPEED, val);
	if (rc < 0)
		return rc;
	return count;
}

static ssize_t wls_tx_speed_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;

	rc = read_property_id(bcdev, pst, XM_PROP_WLS_TX_SPEED);
	if (rc < 0)
		return rc;

	return scnprintf(buf, PAGE_SIZE, "%u", pst->prop[XM_PROP_WLS_TX_SPEED]);
}
static CLASS_ATTR_RW(wls_tx_speed);

static ssize_t reverse_chg_state_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;

	rc = read_property_id(bcdev, pst, XM_PROP_REVERSE_CHG_STATE);
	if (rc < 0)
		return rc;

	return scnprintf(buf, PAGE_SIZE, "%u", pst->prop[XM_PROP_REVERSE_CHG_STATE]);
}
static CLASS_ATTR_RO(reverse_chg_state);
#if 0
static ssize_t wls_fw_state_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;

	rc = read_property_id(bcdev, pst, XM_PROP_WLS_FW_STATE);
	if (rc < 0)
		return rc;

	return scnprintf(buf, PAGE_SIZE, "%u", pst->prop[XM_PROP_WLS_FW_STATE]);
}
static CLASS_ATTR_RO(wls_fw_state);
#endif
static ssize_t wls_car_adapter_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;

	rc = read_property_id(bcdev, pst, XM_PROP_WLS_CAR_ADAPTER);
	if (rc < 0)
		return rc;

	return scnprintf(buf, PAGE_SIZE, "%u", pst->prop[XM_PROP_WLS_CAR_ADAPTER]);
}
static CLASS_ATTR_RO(wls_car_adapter);

static ssize_t rx_vout_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;

	rc = read_property_id(bcdev, pst, XM_PROP_RX_VOUT);
	if (rc < 0)
		return rc;

	return scnprintf(buf, PAGE_SIZE, "%u", pst->prop[XM_PROP_RX_VOUT]);
}
static CLASS_ATTR_RO(rx_vout);

static ssize_t rx_vrect_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;

	rc = read_property_id(bcdev, pst, XM_PROP_RX_VRECT);
	if (rc < 0)
		return rc;

	return scnprintf(buf, PAGE_SIZE, "%u", pst->prop[XM_PROP_RX_VRECT]);
}
static CLASS_ATTR_RO(rx_vrect);

static ssize_t rx_iout_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;

	rc = read_property_id(bcdev, pst, XM_PROP_RX_IOUT);
	if (rc < 0)
		return rc;

	return scnprintf(buf, PAGE_SIZE, "%u", pst->prop[XM_PROP_RX_IOUT]);
}
static CLASS_ATTR_RO(rx_iout);

static ssize_t tx_adapter_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;

	rc = read_property_id(bcdev, pst, XM_PROP_TX_ADAPTER);
	if (rc < 0)
		return rc;

	return scnprintf(buf, PAGE_SIZE, "%u", pst->prop[XM_PROP_TX_ADAPTER]);
}
static CLASS_ATTR_RO(tx_adapter);

static ssize_t op_mode_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;

	rc = read_property_id(bcdev, pst, XM_PROP_OP_MODE);
	if (rc < 0)
		return rc;

	return scnprintf(buf, PAGE_SIZE, "%u", pst->prop[XM_PROP_OP_MODE]);
}
static CLASS_ATTR_RO(op_mode);

static ssize_t wls_die_temp_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;

	rc = read_property_id(bcdev, pst, XM_PROP_WLS_DIE_TEMP);
	if (rc < 0)
		return rc;

	return scnprintf(buf, PAGE_SIZE, "%u", pst->prop[XM_PROP_WLS_DIE_TEMP]);
}
static CLASS_ATTR_RO(wls_die_temp);
#endif

static ssize_t power_max_show(struct class *c,
			struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
				battery_class);
	struct psy_state *xm_pst = &bcdev->psy_list[PSY_TYPE_XM];
	union power_supply_propval val = {0, };
	struct power_supply *usb_psy = NULL;
	int rc, usb_present = 0;
	usb_psy = bcdev->psy_list[PSY_TYPE_USB].psy;
	if (usb_psy != NULL) {
		rc = usb_psy_get_prop(usb_psy, POWER_SUPPLY_PROP_ONLINE, &val);
		if (!rc)
		      usb_present = val.intval;
		else
		      usb_present = 0;
		pr_err("usb_present: %d\n", usb_present);
	}
	if (usb_present) {
		rc = read_property_id(bcdev, xm_pst, XM_PROP_APDO_MAX);
		if (rc < 0)
		      return rc;
		return scnprintf(buf, PAGE_SIZE, "%u", xm_pst->prop[XM_PROP_APDO_MAX]);
	}
	pr_err("tx_adapter:%d\n", xm_pst->prop[XM_PROP_TX_ADAPTER]);
#if defined(CONFIG_MI_WIRELESS)
	switch(xm_pst->prop[XM_PROP_TX_ADAPTER])
	{
		case ADAPTER_XIAOMI_PD_50W:
			return scnprintf(buf, PAGE_SIZE, "%u", 50);
		case ADAPTER_XIAOMI_PD_60W:
		case ADAPTER_XIAOMI_PD_100W:
			return scnprintf(buf, PAGE_SIZE, "%u", 67);
		case ADAPTER_XIAOMI_PD_30W:
		case ADAPTER_VOICE_BOX_30W:
			return scnprintf(buf, PAGE_SIZE, "%u", 30);
		case ADAPTER_XIAOMI_QC3_20W:
		case ADAPTER_XIAOMI_PD_20W:
		case ADAPTER_XIAOMI_CAR_20W:
			return scnprintf(buf, PAGE_SIZE, "%u", 20);
		default:
			return scnprintf(buf, PAGE_SIZE, "%u", 0);
	}
#endif
	return scnprintf(buf, PAGE_SIZE, "%u", 0);
}
static CLASS_ATTR_RO(power_max);

static ssize_t input_suspend_store(struct class *c,
					struct class_attribute *attr,
					const char *buf, size_t count)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	int rc;
	bool val;

	if (kstrtobool(buf, &val))
		return -EINVAL;

	pr_err("set charger input suspend %d\n", val);

	rc = write_property_id(bcdev, &bcdev->psy_list[PSY_TYPE_XM],
				XM_PROP_INPUT_SUSPEND, val);
	if (rc < 0)
		return rc;

	return count;
}

static ssize_t input_suspend_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;

	rc = read_property_id(bcdev, pst, XM_PROP_INPUT_SUSPEND);
	if (rc < 0)
		return rc;

	return scnprintf(buf, PAGE_SIZE, "%u\n", pst->prop[XM_PROP_INPUT_SUSPEND]);
}
static CLASS_ATTR_RW(input_suspend);

static ssize_t night_charging_store(struct class *c,
					struct class_attribute *attr,
					const char *buf, size_t count)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	int rc;
	bool val;

	if (kstrtobool(buf, &val))
		return -EINVAL;

	pr_err("set charger night charging %d\n", val);

	rc = write_property_id(bcdev, &bcdev->psy_list[PSY_TYPE_XM],
				XM_PROP_NIGHT_CHARGING, val);
	if (rc < 0)
		return rc;

	return count;
}

static ssize_t night_charging_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;

	rc = read_property_id(bcdev, pst, XM_PROP_NIGHT_CHARGING);
	if (rc < 0)
		return rc;

	return scnprintf(buf, PAGE_SIZE, "%u\n", pst->prop[XM_PROP_NIGHT_CHARGING]);
}
static CLASS_ATTR_RW(night_charging);

static ssize_t smart_batt_store(struct class *c,
					struct class_attribute *attr,
					const char *buf, size_t count)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	int rc;
	int val;

	if (kstrtoint(buf, 0, &val))
		return -EINVAL;

	pr_err("set smart batt charging %d\n", val);

	rc = write_property_id(bcdev, &bcdev->psy_list[PSY_TYPE_XM],
				XM_PROP_SMART_BATT, val);
	if (rc < 0)
		return rc;

	return count;
}

static ssize_t smart_batt_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;

	rc = read_property_id(bcdev, pst, XM_PROP_SMART_BATT);
	if (rc < 0)
		return rc;

	return scnprintf(buf, PAGE_SIZE, "%u\n", pst->prop[XM_PROP_SMART_BATT]);
}
static CLASS_ATTR_RW(smart_batt);

static ssize_t verify_process_store(struct class *c,
					struct class_attribute *attr,
					const char *buf, size_t count)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	int rc;
	bool val;

	if (kstrtobool(buf, &val))
		return -EINVAL;

	rc = write_property_id(bcdev, &bcdev->psy_list[PSY_TYPE_XM],
				XM_PROP_VERIFY_PROCESS, val);
	if (rc < 0)
		return rc;

	return count;
}

static ssize_t verify_process_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;

	rc = read_property_id(bcdev, pst, XM_PROP_VERIFY_PROCESS);
	if (rc < 0)
		return rc;

	return scnprintf(buf, PAGE_SIZE, "%u\n", pst->prop[XM_PROP_VERIFY_PROCESS]);
}
static CLASS_ATTR_RW(verify_process);


static void usbpd_sha256_bitswap32(unsigned int *array, int len)
{
	int i;

	for (i = 0; i < len; i++) {
		array[i] = BSWAP_32(array[i]);
	}
}


static int usbpd_request_vdm_cmd(struct battery_chg_dev *bcdev, enum uvdm_state cmd, unsigned int *data)
{
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	u32 prop_id, val = 0;

	pr_err("usbpd_request_vdm_cmd:cmd = %d, data = %d\n", cmd, *data);
	switch (cmd) {
	case USBPD_UVDM_CHARGER_VERSION:
		prop_id = XM_PROP_VDM_CMD_CHARGER_VERSION;
		break;
	case USBPD_UVDM_CHARGER_VOLTAGE:
		prop_id = XM_PROP_VDM_CMD_CHARGER_VOLTAGE;
		break;
	case USBPD_UVDM_CHARGER_TEMP:
		prop_id = XM_PROP_VDM_CMD_CHARGER_TEMP;
		break;
	case USBPD_UVDM_SESSION_SEED:
		prop_id = XM_PROP_VDM_CMD_SESSION_SEED;
		usbpd_sha256_bitswap32(data, USBPD_UVDM_SS_LEN);
		val = *data;
		pr_err("SESSION_SEED:data = %d\n", val);
		break;
	case USBPD_UVDM_AUTHENTICATION:
		prop_id = XM_PROP_VDM_CMD_AUTHENTICATION;
		usbpd_sha256_bitswap32(data, USBPD_UVDM_SS_LEN);
		val = *data;
		pr_err("AUTHENTICATION:data = %d\n", val);
		break;
	case USBPD_UVDM_REVERSE_AUTHEN:
                prop_id = XM_PROP_VDM_CMD_REVERSE_AUTHEN;
                usbpd_sha256_bitswap32(data, USBPD_UVDM_SS_LEN);
                val = *data;
                pr_err("AUTHENTICATION:data = %d\n", val);
                break;
	case USBPD_UVDM_REMOVE_COMPENSATION:
		prop_id = XM_PROP_VDM_CMD_REMOVE_COMPENSATION;
		val = *data;
		break;
	case USBPD_UVDM_VERIFIED:
		prop_id = XM_PROP_VDM_CMD_VERIFIED;
		val = *data;
		break;
	default:
		pr_info("cmd:%d is not support\n", cmd);
		return -EINVAL;
	}

	if(cmd == USBPD_UVDM_SESSION_SEED || cmd == USBPD_UVDM_AUTHENTICATION
		|| cmd == USBPD_UVDM_REVERSE_AUTHEN) {
		return write_ss_auth_prop_id(bcdev, &bcdev->psy_list[PSY_TYPE_XM],
				prop_id, data);
	}

	return write_property_id(bcdev, pst, prop_id, val);
}

static ssize_t request_vdm_cmd_store(struct class *c,
					struct class_attribute *attr, const char *buf, size_t count)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	int cmd, rc;
	char buffer[65] = {0};
	u32 data[8] = {0};
	unsigned int ccount;

	if (sscanf(buf, "%d,%64s", &cmd, buffer) != 2)
		return -EINVAL;

	StringToHex(buffer, (u8 *)data, &ccount);
	rc = usbpd_request_vdm_cmd(bcdev, cmd, data);
	if (rc < 0)
		return rc;
	return count;
}

static ssize_t request_vdm_cmd_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;
	u32 prop_id = 0;
	int i;
	char data[16], str_buf[128] = {0};
	enum uvdm_state cmd;

	rc = read_property_id(bcdev, pst, XM_PROP_UVDM_STATE);
	if (rc < 0)
		return rc;

	cmd = pst->prop[XM_PROP_UVDM_STATE];
	pr_info("request_vdm_cmd_show  uvdm_state: %d\n", cmd);

	switch (cmd){
	  case USBPD_UVDM_CHARGER_VERSION:
	  	prop_id = XM_PROP_VDM_CMD_CHARGER_VERSION;
		rc = read_property_id(bcdev, pst, prop_id);
		if (rc < 0)
			return rc;
		return scnprintf(buf, PAGE_SIZE, "%d,%d", cmd, pst->prop[prop_id]);
	  case USBPD_UVDM_CHARGER_TEMP:
	  	prop_id = XM_PROP_VDM_CMD_CHARGER_TEMP;
		rc = read_property_id(bcdev, pst, prop_id);
		if (rc < 0)
			return rc;
		return scnprintf(buf, PAGE_SIZE, "%d,%d", cmd, pst->prop[prop_id]);
	  case USBPD_UVDM_CHARGER_VOLTAGE:
	  	prop_id = XM_PROP_VDM_CMD_CHARGER_VOLTAGE;
		rc = read_property_id(bcdev, pst, prop_id);
		if (rc < 0)
			return rc;
		return scnprintf(buf, PAGE_SIZE, "%d,%d", cmd, pst->prop[prop_id]);
	  case USBPD_UVDM_CONNECT:
	  case USBPD_UVDM_DISCONNECT:
	  case USBPD_UVDM_SESSION_SEED:
	  case USBPD_UVDM_VERIFIED:
	  case USBPD_UVDM_REMOVE_COMPENSATION:
	  case USBPD_UVDM_REVERSE_AUTHEN:
	  	return scnprintf(buf, PAGE_SIZE, "%d,Null", cmd);
	  case USBPD_UVDM_AUTHENTICATION:
	  	prop_id = XM_PROP_VDM_CMD_AUTHENTICATION;
		rc = read_ss_auth_property_id(bcdev, pst, prop_id);
		if (rc < 0)
			return rc;
		pr_info("auth:0x%x 0x%x 0x%x 0x%x\n",
			bcdev->ss_auth_data[0],bcdev->ss_auth_data[1],bcdev->ss_auth_data[2],bcdev->ss_auth_data[3]);
		for (i = 0; i < USBPD_UVDM_SS_LEN; i++) {
			memset(data, 0, sizeof(data));
			snprintf(data, sizeof(data), "%08x", bcdev->ss_auth_data[i]);
			strlcat(str_buf, data, sizeof(str_buf));
		}
		return scnprintf(buf, PAGE_SIZE, "%d,%s", cmd, str_buf);
	  default:
		pr_info("feedbak cmd:%d is not support\n", cmd);
		break;
	}

	return scnprintf(buf, PAGE_SIZE, "%u\n", pst->prop[prop_id]);
}
static CLASS_ATTR_RW(request_vdm_cmd);

static const char * const usbpd_state_strings[] = {
	"UNKNOWN",
	"SNK_Startup",
	"SNK_Ready",
	"SRC_Ready",
};

static ssize_t current_state_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;

	rc = read_property_id(bcdev, pst, XM_PROP_CURRENT_STATE);
	if (rc < 0)
		return rc;
	if (pst->prop[XM_PROP_CURRENT_STATE] == 25)
		return snprintf(buf, PAGE_SIZE, "%s", usbpd_state_strings[1]);
	else if (pst->prop[XM_PROP_CURRENT_STATE] == 31)
		return snprintf(buf, PAGE_SIZE, "%s", usbpd_state_strings[2]);
	else if (pst->prop[XM_PROP_CURRENT_STATE] == 5)
		return snprintf(buf, PAGE_SIZE, "%s", usbpd_state_strings[3]);
	else
		return snprintf(buf, PAGE_SIZE, "%s", usbpd_state_strings[0]);

}
static CLASS_ATTR_RO(current_state);

static ssize_t adapter_id_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;

	rc = read_property_id(bcdev, pst, XM_PROP_ADAPTER_ID);
	if (rc < 0)
		return rc;

	return scnprintf(buf, PAGE_SIZE, "%08x", pst->prop[XM_PROP_ADAPTER_ID]);
}
static CLASS_ATTR_RO(adapter_id);

static ssize_t adapter_svid_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;

	rc = read_property_id(bcdev, pst, XM_PROP_ADAPTER_SVID);
	if (rc < 0)
		return rc;

	return scnprintf(buf, PAGE_SIZE, "%04x", pst->prop[XM_PROP_ADAPTER_SVID]);
}
static CLASS_ATTR_RO(adapter_svid);

static ssize_t pd_verifed_store(struct class *c,
					struct class_attribute *attr,
					const char *buf, size_t count)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	int rc;
	bool val;

	if (kstrtobool(buf, &val))
		return -EINVAL;

	rc = write_property_id(bcdev, &bcdev->psy_list[PSY_TYPE_XM],
				XM_PROP_PD_VERIFED, val);
	if (rc < 0)
		return rc;

	return count;
}

static ssize_t pd_verifed_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;

	rc = read_property_id(bcdev, pst, XM_PROP_PD_VERIFED);
	if (rc < 0)
		return rc;

	return scnprintf(buf, PAGE_SIZE, "%u\n", pst->prop[XM_PROP_PD_VERIFED]);
}
static CLASS_ATTR_RW(pd_verifed);

static ssize_t pdo2_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;

	rc = read_property_id(bcdev, pst, XM_PROP_PDO2);
	if (rc < 0)
		return rc;

	return scnprintf(buf, PAGE_SIZE, "%08x\n", pst->prop[XM_PROP_PDO2]);
}
static CLASS_ATTR_RO(pdo2);

static ssize_t fastchg_mode_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;

	rc = read_property_id(bcdev, pst, XM_PROP_FASTCHGMODE);
	if (rc < 0)
		return rc;

	return scnprintf(buf, PAGE_SIZE, "%u\n", pst->prop[XM_PROP_FASTCHGMODE]);
}
static CLASS_ATTR_RO(fastchg_mode);

static ssize_t apdo_max_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;

	rc = read_property_id(bcdev, pst, XM_PROP_APDO_MAX);
	if (rc < 0)
		return rc;

	return scnprintf(buf, PAGE_SIZE, "%u\n", pst->prop[XM_PROP_APDO_MAX]);
}
static CLASS_ATTR_RO(apdo_max);

static ssize_t thermal_remove_store(struct class *c,
					struct class_attribute *attr,
					const char *buf, size_t count)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	int rc;
	int val;

	if (kstrtoint(buf, 10, &val))
		return -EINVAL;

	rc = write_property_id(bcdev, &bcdev->psy_list[PSY_TYPE_XM],
				XM_PROP_THERMAL_REMOVE, val);
	if (rc < 0)
		return rc;

	return count;
}

static ssize_t thermal_remove_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;

	rc = read_property_id(bcdev, pst, XM_PROP_THERMAL_REMOVE);
	if (rc < 0)
		return rc;

	return scnprintf(buf, PAGE_SIZE, "%u\n", pst->prop[XM_PROP_THERMAL_REMOVE]);
}
static CLASS_ATTR_RW(thermal_remove);

static ssize_t fg_rm_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;

	rc = read_property_id(bcdev, pst, XM_PROP_FG_RM);
	if (rc < 0)
		return rc;

	return scnprintf(buf, PAGE_SIZE, "%u\n", pst->prop[XM_PROP_FG_RM]);
}
static CLASS_ATTR_RO(fg_rm);


static ssize_t mtbf_current_store(struct class *c,
					struct class_attribute *attr,
					const char *buf, size_t count)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	int rc;
	int val;

	if (kstrtoint(buf, 10, &val))
		return -EINVAL;

	rc = write_property_id(bcdev, &bcdev->psy_list[PSY_TYPE_XM],
				XM_PROP_MTBF_CURRENT, val);
	if (rc < 0)
		return rc;

	return count;
}

static ssize_t mtbf_current_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;

	rc = read_property_id(bcdev, pst, XM_PROP_MTBF_CURRENT);
	if (rc < 0)
		return rc;

	return scnprintf(buf, PAGE_SIZE, "%u\n", pst->prop[XM_PROP_MTBF_CURRENT]);
}
static CLASS_ATTR_RW(mtbf_current);


static ssize_t fake_temp_store(struct class *c,
					struct class_attribute *attr,
					const char *buf, size_t count)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	int rc;
	int val;

	if (kstrtoint(buf, 10, &val))
		return -EINVAL;

	rc = write_property_id(bcdev, &bcdev->psy_list[PSY_TYPE_XM],
				XM_PROP_FAKE_TEMP, val);
	if (rc < 0)
		return rc;

	return count;
}

static ssize_t fake_temp_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;

	rc = read_property_id(bcdev, pst, XM_PROP_FAKE_TEMP);
	if (rc < 0)
		return rc;

	return scnprintf(buf, PAGE_SIZE, "%d\n", (s32)pst->prop[XM_PROP_FAKE_TEMP]);
}
static CLASS_ATTR_RW(fake_temp);

static ssize_t qbg_vbat_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;

	rc = read_property_id(bcdev, pst, XM_PROP_QBG_VBAT);
	if (rc < 0)
		return rc;

	return scnprintf(buf, PAGE_SIZE, "%u\n", pst->prop[XM_PROP_QBG_VBAT]);
}
static CLASS_ATTR_RO(qbg_vbat);

static ssize_t vph_pwr_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;

	rc = read_property_id(bcdev, pst, XM_PROP_QBG_VPH_PWR);
	if (rc < 0)
		return rc;

	return scnprintf(buf, PAGE_SIZE, "%d\n", pst->prop[XM_PROP_QBG_VPH_PWR]);
}
static CLASS_ATTR_RO(vph_pwr);


static ssize_t qbg_temp_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;

	rc = read_property_id(bcdev, pst, XM_PROP_QBG_TEMP);
	if (rc < 0)
		return rc;

	return scnprintf(buf, PAGE_SIZE, "%d\n", pst->prop[XM_PROP_QBG_TEMP]);
}
static CLASS_ATTR_RO(qbg_temp);

static ssize_t typec_mode_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;

	rc = read_property_id(bcdev, pst, XM_PROP_TYPEC_MODE);
	if (rc < 0)
		return rc;

	return scnprintf(buf, PAGE_SIZE, "%s\n", power_supply_usbc_text[pst->prop[XM_PROP_TYPEC_MODE]]);
}
static CLASS_ATTR_RO(typec_mode);

static ssize_t fg1_qmax_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;

	rc = read_property_id(bcdev, pst, XM_PROP_FG1_QMAX);
	if (rc < 0)
		return rc;

	return scnprintf(buf, PAGE_SIZE, "%d\n", pst->prop[XM_PROP_FG1_QMAX]);
}
static CLASS_ATTR_RO(fg1_qmax);

static ssize_t fg1_rm_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;

	rc = read_property_id(bcdev, pst, XM_PROP_FG1_RM);
	if (rc < 0)
		return rc;

	return scnprintf(buf, PAGE_SIZE, "%d\n", pst->prop[XM_PROP_FG1_RM]);
}
static CLASS_ATTR_RO(fg1_rm);

static ssize_t fg1_fcc_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;

	rc = read_property_id(bcdev, pst, XM_PROP_FG1_FCC);
	if (rc < 0)
		return rc;

	return scnprintf(buf, PAGE_SIZE, "%d\n", pst->prop[XM_PROP_FG1_FCC]);
}
static CLASS_ATTR_RO(fg1_fcc);

static ssize_t fg1_soh_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;

	rc = read_property_id(bcdev, pst, XM_PROP_FG1_SOH);
	if (rc < 0)
		return rc;

	return scnprintf(buf, PAGE_SIZE, "%d\n", pst->prop[XM_PROP_FG1_SOH]);
}
static CLASS_ATTR_RO(fg1_soh);

static ssize_t fg1_fcc_soh_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;

	rc = read_property_id(bcdev, pst, XM_PROP_FG1_FCC_SOH);
	if (rc < 0)
		return rc;

	return scnprintf(buf, PAGE_SIZE, "%d\n", pst->prop[XM_PROP_FG1_FCC_SOH]);
}
static CLASS_ATTR_RO(fg1_fcc_soh);

static ssize_t fg1_cycle_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;

	rc = read_property_id(bcdev, pst, XM_PROP_FG1_CYCLE);
	if (rc < 0)
		return rc;

	return scnprintf(buf, PAGE_SIZE, "%d\n", pst->prop[XM_PROP_FG1_CYCLE]);
}
static CLASS_ATTR_RO(fg1_cycle);

static ssize_t fg1_fastcharge_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;

	rc = read_property_id(bcdev, pst, XM_PROP_FG1_FAST_CHARGE);
	if (rc < 0)
		return rc;

	return scnprintf(buf, PAGE_SIZE, "%d\n", pst->prop[XM_PROP_FG1_FAST_CHARGE]);
}
static CLASS_ATTR_RO(fg1_fastcharge);

static ssize_t fg1_current_max_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;

	rc = read_property_id(bcdev, pst, XM_PROP_FG1_CURRENT_MAX);
	if (rc < 0)
		return rc;

	return scnprintf(buf, PAGE_SIZE, "%d\n", pst->prop[XM_PROP_FG1_CURRENT_MAX]);
}
static CLASS_ATTR_RO(fg1_current_max);

static ssize_t fg1_vol_max_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;

	rc = read_property_id(bcdev, pst, XM_PROP_FG1_VOL_MAX);
	if (rc < 0)
		return rc;

	return scnprintf(buf, PAGE_SIZE, "%d\n", pst->prop[XM_PROP_FG1_VOL_MAX]);
}
static CLASS_ATTR_RO(fg1_vol_max);

static ssize_t fg1_tsim_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;

	rc = read_property_id(bcdev, pst, XM_PROP_FG1_TSIM);
	if (rc < 0)
		return rc;

	return scnprintf(buf, PAGE_SIZE, "%d\n", pst->prop[XM_PROP_FG1_TSIM]);
}
static CLASS_ATTR_RO(fg1_tsim);

static ssize_t fg1_tambient_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;

	rc = read_property_id(bcdev, pst, XM_PROP_FG1_TAMBIENT);
	if (rc < 0)
		return rc;

	return scnprintf(buf, PAGE_SIZE, "%d\n", pst->prop[XM_PROP_FG1_TAMBIENT]);
}
static CLASS_ATTR_RO(fg1_tambient);

static ssize_t fg1_tremq_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;

	rc = read_property_id(bcdev, pst, XM_PROP_FG1_TREMQ);
	if (rc < 0)
		return rc;

	return scnprintf(buf, PAGE_SIZE, "%d\n", pst->prop[XM_PROP_FG1_TREMQ]);
}
static CLASS_ATTR_RO(fg1_tremq);

static ssize_t fg1_tfullq_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;

	rc = read_property_id(bcdev, pst, XM_PROP_FG1_TFULLQ);
	if (rc < 0)
		return rc;

	return scnprintf(buf, PAGE_SIZE, "%d\n", pst->prop[XM_PROP_FG1_TFULLQ]);
}
static CLASS_ATTR_RO(fg1_tfullq);

static ssize_t shipmode_count_reset_store(struct class *c,
					struct class_attribute *attr,
					const char *buf, size_t count)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	int rc;
	int val;

	if (kstrtoint(buf, 10, &val))
		return -EINVAL;

	rc = write_property_id(bcdev, &bcdev->psy_list[PSY_TYPE_XM],
				XM_PROP_SHIPMODE_COUNT_RESET, val);
	if (rc < 0)
		return rc;

	return count;
}

static ssize_t shipmode_count_reset_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;

	rc = read_property_id(bcdev, pst, XM_PROP_SHIPMODE_COUNT_RESET);
	if (rc < 0)
		return rc;

	return scnprintf(buf, PAGE_SIZE, "%u\n", pst->prop[XM_PROP_SHIPMODE_COUNT_RESET]);
}
static CLASS_ATTR_RW(shipmode_count_reset);

static ssize_t sport_mode_store(struct class *c,
					struct class_attribute *attr,
					const char *buf, size_t count)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	int rc;
	int val;

	if (kstrtoint(buf, 10, &val))
		return -EINVAL;

	rc = write_property_id(bcdev, &bcdev->psy_list[PSY_TYPE_XM],
				XM_PROP_SPORT_MODE, val);
	if (rc < 0)
		return rc;

	return count;
}

static ssize_t sport_mode_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;

	rc = read_property_id(bcdev, pst, XM_PROP_SPORT_MODE);
	if (rc < 0)
		return rc;

	return scnprintf(buf, PAGE_SIZE, "%u\n", pst->prop[XM_PROP_SPORT_MODE]);
}
static CLASS_ATTR_RW(sport_mode);

#ifdef CONFIG_QTI_BATTERY_TAOYAO_STOCK
/* These attributes use the property IDs from the stock taoyao module. */
#define XM_STOCK_ATTR_RO(_name, _prop, _format)				       \
static ssize_t _name##_show(struct class *c,				       \
			    struct class_attribute *attr, char *buf)	       \
{									       \
	struct battery_chg_dev *bcdev =					       \
		container_of(c, struct battery_chg_dev, battery_class);	       \
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];		       \
	int rc;								       \
									       \
	rc = read_property_id(bcdev, pst, _prop);			       \
	if (rc < 0)							       \
		return rc;						       \
									       \
	return scnprintf(buf, PAGE_SIZE, _format "\n", pst->prop[_prop]);      \
}									       \
static CLASS_ATTR_RO(_name)

XM_STOCK_ATTR_RO(fg1_rsoc, XM_PROP_FG1_RSOC, "%d");
XM_STOCK_ATTR_RO(fg1_ai, XM_PROP_FG1_AI, "%d");
XM_STOCK_ATTR_RO(last_node, XM_PROP_LAST_NODE, "%u");
#undef XM_STOCK_ATTR_RO
#else
static ssize_t cell1_volt_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;

	rc = read_property_id(bcdev, pst, XM_PROP_CELL1_VOLT);
	if (rc < 0)
		return rc;

	return scnprintf(buf, PAGE_SIZE, "%u\n", pst->prop[XM_PROP_CELL1_VOLT]);
}
static CLASS_ATTR_RO(cell1_volt);

static ssize_t cell2_volt_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;

	rc = read_property_id(bcdev, pst, XM_PROP_CELL2_VOLT);
	if (rc < 0)
		return rc;

	return scnprintf(buf, PAGE_SIZE, "%u\n", pst->prop[XM_PROP_CELL2_VOLT]);
}
static CLASS_ATTR_RO(cell2_volt);

static ssize_t fg_vendor_show(struct class *c,
					struct class_attribute *attr, char *buf)
{
	struct battery_chg_dev *bcdev = container_of(c, struct battery_chg_dev,
						battery_class);
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_XM];
	int rc;

	rc = read_property_id(bcdev, pst, XM_PROP_FG_VENDOR_ID);
	if (rc < 0)
		return rc;

	return scnprintf(buf, PAGE_SIZE, "%d\n", pst->prop[XM_PROP_FG_VENDOR_ID]);
}
static CLASS_ATTR_RO(fg_vendor);
#endif

static struct attribute *battery_class_attrs[] = {
	&class_attr_soh.attr,
	&class_attr_resistance.attr,
	&class_attr_moisture_detection_status.attr,
	&class_attr_moisture_detection_en.attr,
	&class_attr_wireless_boost_en.attr,
	&class_attr_wireless_register.attr,
	&class_attr_wireless_input_curr.attr,
	&class_attr_fake_soc.attr,
	&class_attr_wireless_fw_update.attr,
	&class_attr_wireless_fw_force_update.attr,
	&class_attr_wireless_fw_version.attr,
	&class_attr_wireless_fw_crc.attr,
	&class_attr_ship_mode_en.attr,
	&class_attr_real_type.attr,
	&class_attr_resistance_id.attr,
	&class_attr_verify_digest.attr,
	&class_attr_verify_slave_flag.attr,
	&class_attr_connector_temp.attr,
	&class_attr_authentic.attr,
	&class_attr_chip_ok.attr,
#if defined(CONFIG_DUAL_FUEL_GAUGE)
	&class_attr_slave_chip_ok.attr,
	&class_attr_slave_authentic.attr,
	&class_attr_fg1_vol.attr,
	&class_attr_fg1_soc.attr,
	&class_attr_fg1_temp.attr,
	&class_attr_fg1_ibatt.attr,
	&class_attr_fg2_vol.attr,
	&class_attr_fg2_soc.attr,
	&class_attr_fg2_temp.attr,
	&class_attr_fg2_ibatt.attr,
	&class_attr_fg2_qmax.attr,
	&class_attr_fg2_rm.attr,
	&class_attr_fg2_fcc.attr,
	&class_attr_fg2_soh.attr,
	&class_attr_fg2_fcc_soh.attr,
	&class_attr_fg2_cycle.attr,
	&class_attr_fg2_fastcharge.attr,
	&class_attr_fg2_current_max.attr,
	&class_attr_fg2_vol_max.attr,
	&class_attr_fg2_tsim.attr,
	&class_attr_fg2_tambient.attr,
	&class_attr_fg2_tremq.attr,
	&class_attr_fg2_tfullq.attr,
	&class_attr_is_old_hw.attr,
#endif
	&class_attr_vbus_disable.attr,
	&class_attr_cc_orientation.attr,
	&class_attr_slave_batt_present.attr,
#if defined(CONFIG_BQ2597X)
	&class_attr_bq2597x_chip_ok.attr,
	&class_attr_bq2597x_slave_chip_ok.attr,
	&class_attr_bq2597x_bus_current.attr,
	&class_attr_bq2597x_slave_bus_current.attr,
	&class_attr_bq2597x_bus_delta.attr,
	&class_attr_bq2597x_bus_voltage.attr,
	&class_attr_bq2597x_battery_present.attr,
	&class_attr_bq2597x_slave_battery_present.attr,
	&class_attr_bq2597x_battery_voltage.attr,
	&class_attr_cool_mode.attr,
#endif
	&class_attr_bt_transfer_start.attr,
	&class_attr_master_smb1396_online.attr,
	&class_attr_master_smb1396_iin.attr,
	&class_attr_slave_smb1396_online.attr,
	&class_attr_slave_smb1396_iin.attr,
	&class_attr_smb_iin_diff.attr,
	&class_attr_soc_decimal.attr,
	&class_attr_shutdown_delay.attr,
	&class_attr_soc_decimal_rate.attr,
#if defined(CONFIG_MI_WIRELESS)
	/* wireless charge attrs */
	&class_attr_tx_mac.attr,
	&class_attr_rx_cr.attr,
	&class_attr_rx_cep.attr,
	&class_attr_bt_state.attr,
	&class_attr_reverse_chg_mode.attr,
	&class_attr_reverse_chg_state.attr,
	//&class_attr_wls_fw_state.attr,
	&class_attr_wireless_chip_fw.attr,
	&class_attr_wls_bin.attr,
	&class_attr_rx_vout.attr,
	&class_attr_rx_vrect.attr,
	&class_attr_rx_iout.attr,
	&class_attr_tx_adapter.attr,
	&class_attr_op_mode.attr,
	&class_attr_wls_die_temp.attr,
	&class_attr_wls_car_adapter.attr,
	&class_attr_wls_tx_speed.attr,
#endif
	/*****************************/
	&class_attr_input_suspend.attr,
	&class_attr_verify_process.attr,
	&class_attr_request_vdm_cmd.attr,
	&class_attr_current_state.attr,
	&class_attr_adapter_id.attr,
	&class_attr_adapter_svid.attr,
	&class_attr_pd_verifed.attr,
	&class_attr_pdo2.attr,
	&class_attr_restrict_chg.attr,
	&class_attr_restrict_cur.attr,
	&class_attr_usb_real_type.attr,
	&class_attr_usb_typec_compliant.attr,
	&class_attr_charging_enabled.attr,
	&class_attr_fastchg_mode.attr,
	&class_attr_apdo_max.attr,
	&class_attr_thermal_remove.attr,
	&class_attr_voter_debug.attr,
	&class_attr_fg_rm.attr,
	&class_attr_wlscharge_control_limit.attr,
	&class_attr_mtbf_current.attr,
	&class_attr_fake_temp.attr,
	&class_attr_qbg_vbat.attr,
	&class_attr_vph_pwr.attr,
	&class_attr_qbg_temp.attr,
	&class_attr_typec_mode.attr,
	&class_attr_night_charging.attr,
	&class_attr_smart_batt.attr,
	&class_attr_fg1_qmax.attr,
	&class_attr_fg1_rm.attr,
	&class_attr_fg1_fcc.attr,
	&class_attr_fg1_soh.attr,
	&class_attr_fg1_fcc_soh.attr,
	&class_attr_fg1_cycle.attr,
	&class_attr_fg1_fastcharge.attr,
	&class_attr_fg1_current_max.attr,
	&class_attr_fg1_vol_max.attr,
	&class_attr_fg1_tsim.attr,
	&class_attr_fg1_tambient.attr,
	&class_attr_fg1_tremq.attr,
	&class_attr_fg1_tfullq.attr,
	&class_attr_shipmode_count_reset.attr,
	&class_attr_sport_mode.attr,
#ifdef CONFIG_QTI_BATTERY_TAOYAO_STOCK
	&class_attr_fg1_rsoc.attr,
	&class_attr_fg1_ai.attr,
	&class_attr_last_node.attr,
#else
	&class_attr_cell1_volt.attr,
	&class_attr_cell2_volt.attr,
	&class_attr_fg_vendor.attr,
#endif
	&class_attr_power_max.attr,
	&class_attr_batt_resilience.attr,
	&class_attr_kick.attr,
	NULL,
};
ATTRIBUTE_GROUPS(battery_class);

#ifdef CONFIG_DEBUG_FS
static void battery_chg_add_debugfs(struct battery_chg_dev *bcdev)
{
	int rc;
	struct dentry *dir, *file;

	dir = debugfs_create_dir("battery_charger", NULL);
	if (IS_ERR(dir)) {
		rc = PTR_ERR(dir);
		pr_err("Failed to create charger debugfs directory, rc=%d\n",
			rc);
		return;
	}

	file = debugfs_create_bool("block_tx", 0600, dir, &bcdev->block_tx);
	if (IS_ERR(file)) {
		rc = PTR_ERR(file);
		pr_err("Failed to create block_tx debugfs file, rc=%d\n",
			rc);
		goto error;
	}

	bcdev->debugfs_dir = dir;

	return;
error:
	debugfs_remove_recursive(dir);
}
#else
static void battery_chg_add_debugfs(struct battery_chg_dev *bcdev) { }
#endif

#define MAX_UEVENT_LENGTH 50
static void xm_uevent_fill(struct battery_chg_dev *bcdev,
			   ssize_t (*show)(struct class *,
					   struct class_attribute *, char *),
			   char *prop_buf, char *dst, size_t prefix_len)
{
	ssize_t rc;

	prop_buf[0] = '\0';
	rc = show(&bcdev->battery_class, NULL, prop_buf);
	if (rc < 0)
		dst[prefix_len] = '\0';
	else
		strscpy(dst + prefix_len, prop_buf,
			(MAX_UEVENT_LENGTH + 1) - prefix_len);
}

static void generate_xm_charge_uvent(struct work_struct *work)
{
	struct battery_chg_dev *bcdev = container_of(work, struct battery_chg_dev, xm_prop_change_work.work);

	static char uevent_string[][MAX_UEVENT_LENGTH+1] = {
#if defined(CONFIG_MI_WIRELESS)
		"POWER_SUPPLY_REVERSE_CHG_STATE=\n",	//length=31+1
		"POWER_SUPPLY_REVERSE_CHG_MODE=\n",	//length=30+1
		"POWER_SUPPLY_TX_MAC=\n",		//length=20+16
		"POWER_SUPPLY_RX_CEP=\n",		//length=20+16
		"POWER_SUPPLY_RX_CR=\n",		//length=19+8
		//"POWER_SUPPLY_WLS_FW_STATE=\n",	//length=26+1
		"POWER_SUPPLY_WLS_CAR_ADAPTER=\n",//length=29+1
#endif
		"POWER_SUPPLY_SOC_DECIMAL=\n",	//length=31+8
		"POWER_SUPPLY_SOC_DECIMAL_RATE=\n",	//length=31+8
		"POWER_SUPPLY_SHUTDOWN_DELAY=\n",//28+8
#if defined(CONFIG_MI_WIRELESS) || !defined(CONFIG_QTI_BATTERY_TAOYAO_STOCK)
		"POWER_SUPPLY_VBUS_DISABLE=\n",//length=26+1
#endif
	};
	static char *envp[] = {
		uevent_string[0],
		uevent_string[1],
		uevent_string[2],
#if defined(CONFIG_MI_WIRELESS) || !defined(CONFIG_QTI_BATTERY_TAOYAO_STOCK)
		uevent_string[3],
#endif
#if defined(CONFIG_MI_WIRELESS)
		uevent_string[3],
		uevent_string[4],
		uevent_string[5],
		uevent_string[6],
		uevent_string[7],
		uevent_string[8],
#endif
		NULL,

	};
	char *prop_buf = NULL;

	prop_buf = (char *)get_zeroed_page(GFP_KERNEL);
	if (!prop_buf)
		return;

#if defined(CONFIG_MI_WIRELESS)
	/*add our prop start*/
	xm_uevent_fill(bcdev, reverse_chg_state_show, prop_buf, uevent_string[0], 31);
	xm_uevent_fill(bcdev, reverse_chg_mode_show, prop_buf, uevent_string[1], 30);
	xm_uevent_fill(bcdev, tx_mac_show, prop_buf, uevent_string[2], 20);
	xm_uevent_fill(bcdev, rx_cep_show, prop_buf, uevent_string[3], 20);
	xm_uevent_fill(bcdev, rx_cr_show, prop_buf, uevent_string[4], 19);
	xm_uevent_fill(bcdev, wls_car_adapter_show, prop_buf, uevent_string[5], 29);
	xm_uevent_fill(bcdev, soc_decimal_show, prop_buf, uevent_string[6], 25);
	xm_uevent_fill(bcdev, soc_decimal_rate_show, prop_buf, uevent_string[7], 30);
	xm_uevent_fill(bcdev, shutdown_delay_show, prop_buf, uevent_string[8], 28);
	xm_uevent_fill(bcdev, vbus_disable_show, prop_buf, uevent_string[9], 26);

	dev_dbg(bcdev->dev, "uevent : %s %s %s %s %s %s %s %s %s %s\n",
		envp[0], envp[1], envp[2], envp[3], envp[4], envp[5], envp[6], envp[7], envp[8], envp[9]);
#else
	xm_uevent_fill(bcdev, soc_decimal_show, prop_buf, uevent_string[0], 25);
	xm_uevent_fill(bcdev, soc_decimal_rate_show, prop_buf, uevent_string[1], 30);
	xm_uevent_fill(bcdev, shutdown_delay_show, prop_buf, uevent_string[2], 28);

#ifndef CONFIG_QTI_BATTERY_TAOYAO_STOCK
	xm_uevent_fill(bcdev, vbus_disable_show, prop_buf, uevent_string[3], 26);
	dev_dbg(bcdev->dev, "uevent : %s %s %s %s\n",
		envp[0], envp[1], envp[2], envp[3]);
#else
	dev_dbg(bcdev->dev, "uevent : %s %s %s\n",
		envp[0], envp[1], envp[2]);
#endif
#endif

	/*add our prop end*/

	kobject_uevent_env(&bcdev->dev->kobj, KOBJ_CHANGE, envp);

	free_page((unsigned long)prop_buf);
	return;
}

#define CHARGING_PERIOD_S		30
#define DISCHARGE_PERIOD_S		300

static void xm_charger_debug_info_print_work(struct work_struct *work)
{
	struct battery_chg_dev *bcdev = container_of(work, struct battery_chg_dev, charger_debug_info_print_work.work);
	struct power_supply *usb_psy = NULL;
	int rc, usb_present = 0;
	int vbus_vol_uv, ibus_ua;
	int interval = DISCHARGE_PERIOD_S;
	union power_supply_propval val = {0, };

	usb_psy = bcdev->psy_list[PSY_TYPE_USB].psy;
	if (usb_psy != NULL) {
		rc = usb_psy_get_prop(usb_psy, POWER_SUPPLY_PROP_ONLINE, &val);
		if (!rc)
			usb_present = val.intval;
		else
			usb_present = 0;
		pr_err("usb_present: %d\n", usb_present);
	} else {
		return;
	}

	if (usb_present == 1) {
		rc = usb_psy_get_prop(usb_psy, POWER_SUPPLY_PROP_VOLTAGE_NOW, &val);
		if (!rc)
			vbus_vol_uv = val.intval;
		else
			vbus_vol_uv = 0;

		rc = usb_psy_get_prop(usb_psy, POWER_SUPPLY_PROP_CURRENT_NOW, &val);
		if (!rc)
			ibus_ua = val.intval;
		else
			ibus_ua = 0;

		pr_err("vbus_vol_uv: %d, ibus_ua: %d\n", vbus_vol_uv, ibus_ua);
		interval = CHARGING_PERIOD_S;
	} else {
		interval = DISCHARGE_PERIOD_S;
	}

	schedule_delayed_work(&bcdev->charger_debug_info_print_work, interval * HZ);
}

static int battery_chg_parse_dt(struct battery_chg_dev *bcdev)
{
	struct device_node *node = bcdev->dev->of_node;
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_BATTERY];
	int rc, len;
	u32 fallback_fcc = DEFAULT_RESTRICT_FCC_UA;

	of_property_read_string(node, "qcom,wireless-fw-name",
				&bcdev->wls_fw_name);

	bcdev->support_wireless_charge = of_property_read_bool(node, "mi,support-wireless");
	bcdev->support_2s_charging = of_property_read_bool(node, "mi,support-2s-charging");
	/*
	 * The Coulomb counter on this pack is not seeded reliably: it can read
	 * 15-20 points below the ADSP estimate right after a reboot, and the
	 * driver used to publish that counter value as the battery percentage
	 * (98 -> 74 -> 65 jumps). The ADSP capacity is the firmware's own fused
	 * estimate and is what stock ships; make it the source of truth and keep
	 * the counter-based path opt-in for boards that are known to have a
	 * well-seeded gauge.
	 */
	bcdev->use_charge_counter_soc_calib =
		of_property_read_bool(node, "mi,use-charge-counter-soc-calibration");

	bcdev->thermal_fcc_ua = fallback_fcc;

	rc = of_property_count_elems_of_size(node, "qcom,thermal-mitigation",
						sizeof(u32));
	if (rc <= 0)
		return 0;

	len = rc;

	bcdev->thermal_levels = devm_kcalloc(bcdev->dev, len + 1,
					sizeof(*bcdev->thermal_levels),
					GFP_KERNEL);
	if (!bcdev->thermal_levels)
		return -ENOMEM;

	rc = of_property_read_u32_array(node, "qcom,thermal-mitigation",
					&bcdev->thermal_levels[1], len);
	if (rc < 0) {
		pr_err("Error in reading qcom,thermal-mitigation, rc=%d\n", rc);
		return rc;
	}

	if (bcdev->thermal_levels[1] > fallback_fcc)
		fallback_fcc = bcdev->thermal_levels[1];

	/*
	 * Element 0 is for normal charging current. BATT_CHG_CTRL_LIM_MAX is
	 * either unavailable prior to GLINK link-up or returns thermal level count
	 * on Xiaomi ADSP; seed with the highest DT level and refresh on link-up.
	 */
	if (pst->prop[BATT_CHG_CTRL_LIM_MAX] >= 100000)
		fallback_fcc = pst->prop[BATT_CHG_CTRL_LIM_MAX];

	bcdev->thermal_levels[0] = fallback_fcc;
	bcdev->num_dt_thermal_levels = len + 1;
	bcdev->num_thermal_levels = MAX_THERMAL_LEVEL;
	bcdev->thermal_fcc_ua = fallback_fcc;

	return 0;
}

#define FB_BLANK 1
#define FB_UNBLANK 0
static int fb_notifier_callback(struct notifier_block *nb,
				unsigned long val, void *data)
{
	struct battery_chg_dev *bcdev = container_of(nb, struct battery_chg_dev,
						     fb_notifier);
	struct mi_disp_notifier *evdata = data;
	unsigned int blank;

	if(val != MI_DISP_DPMS_EVENT)
		return NOTIFY_OK;

	if (evdata && evdata->data && bcdev) {
		blank = *(int *)(evdata->data);
		pr_debug("val:%lu,blank:%u\n", val, blank);

		if ((blank == MI_DISP_DPMS_POWERDOWN ||
			blank == MI_DISP_DPMS_LP1 || blank == MI_DISP_DPMS_LP2)) {
			WRITE_ONCE(bcdev->blank_state, FB_BLANK);
			battery_chg_notify_disable(bcdev);
		} else if (blank == MI_DISP_DPMS_ON) {
			WRITE_ONCE(bcdev->blank_state, FB_UNBLANK);
			battery_chg_notify_enable(bcdev);
		}

		schedule_work(&bcdev->fb_notifier_work);
	}
	return NOTIFY_OK;
}

static int register_extcon_conn_type(struct battery_chg_dev *bcdev)
{
	struct psy_state *pst = &bcdev->psy_list[PSY_TYPE_USB];
	int rc;

	rc = read_property_id(bcdev, pst, USB_CONNECTOR_TYPE);
	if (rc < 0) {
		pr_err("Failed to read prop USB_CONNECTOR_TYPE, rc=%d\n",
			rc);
		return rc;
	}

	bcdev->connector_type = pst->prop[USB_CONNECTOR_TYPE];
	bcdev->usb_prev_mode = EXTCON_NONE;

	bcdev->extcon = devm_extcon_dev_allocate(bcdev->dev,
						bcdev_usb_extcon_cable);
	if (IS_ERR(bcdev->extcon)) {
		rc = PTR_ERR(bcdev->extcon);
		pr_err("Failed to allocate extcon device rc=%d\n", rc);
		return rc;
	}

	rc = devm_extcon_dev_register(bcdev->dev, bcdev->extcon);
	if (rc < 0) {
		pr_err("Failed to register extcon device rc=%d\n", rc);
		return rc;
	}
	rc = extcon_set_property_capability(bcdev->extcon, EXTCON_USB,
					    EXTCON_PROP_USB_SS);
	rc |= extcon_set_property_capability(bcdev->extcon,
					     EXTCON_USB_HOST, EXTCON_PROP_USB_SS);
	if (rc < 0)
		pr_err("failed to configure extcon capabilities rc=%d\n", rc);
	else
		pr_debug("Registered extcon, connector_type %s\n",
			 bcdev->connector_type ? "uusb" : "Typec");

	return rc;
}

static int battery_chg_probe(struct platform_device *pdev)
{
	struct battery_chg_dev *bcdev;
	struct device *dev = &pdev->dev;
	struct pmic_glink_client_data client_data = { };
	int rc, i;

	dev_err(dev, "battery_chg_probe start\n");
  	msleep(50);

	bcdev = devm_kzalloc(&pdev->dev, sizeof(*bcdev), GFP_KERNEL);
	if (!bcdev)
		return -ENOMEM;

	bcdev->psy_list[PSY_TYPE_BATTERY].map = battery_prop_map;
	bcdev->psy_list[PSY_TYPE_BATTERY].prop_count = BATT_PROP_MAX;
	bcdev->psy_list[PSY_TYPE_BATTERY].opcode_get = BC_BATTERY_STATUS_GET;
	bcdev->psy_list[PSY_TYPE_BATTERY].opcode_set = BC_BATTERY_STATUS_SET;
	bcdev->psy_list[PSY_TYPE_USB].map = usb_prop_map;
	bcdev->psy_list[PSY_TYPE_USB].prop_count = USB_PROP_MAX;
	bcdev->psy_list[PSY_TYPE_USB].opcode_get = BC_USB_STATUS_GET;
	bcdev->psy_list[PSY_TYPE_USB].opcode_set = BC_USB_STATUS_SET;
	bcdev->psy_list[PSY_TYPE_WLS].map = wls_prop_map;
	bcdev->psy_list[PSY_TYPE_WLS].prop_count = WLS_PROP_MAX;
	bcdev->psy_list[PSY_TYPE_WLS].opcode_get = BC_WLS_STATUS_GET;
	bcdev->psy_list[PSY_TYPE_WLS].opcode_set = BC_WLS_STATUS_SET;
	bcdev->psy_list[PSY_TYPE_XM].map = xm_prop_map;
	bcdev->psy_list[PSY_TYPE_XM].prop_count = XM_PROP_MAX;
	bcdev->psy_list[PSY_TYPE_XM].opcode_get = BC_XM_STATUS_GET;
	bcdev->psy_list[PSY_TYPE_XM].opcode_set = BC_XM_STATUS_SET;

	for (i = 0; i < PSY_TYPE_MAX; i++) {
		bcdev->psy_list[i].prop =
			devm_kcalloc(&pdev->dev, bcdev->psy_list[i].prop_count,
					sizeof(u32), GFP_KERNEL);
		if (!bcdev->psy_list[i].prop)
			return -ENOMEM;
	}

	bcdev->psy_list[PSY_TYPE_BATTERY].model =
		devm_kzalloc(&pdev->dev, MAX_STR_LEN, GFP_KERNEL);
	if (!bcdev->psy_list[PSY_TYPE_BATTERY].model)
		return -ENOMEM;
	bcdev->digest=
		devm_kzalloc(&pdev->dev, BATTERY_DIGEST_LEN, GFP_KERNEL);
	if (!bcdev->digest)
		return -ENOMEM;
	bcdev->ss_auth_data=
		devm_kzalloc(&pdev->dev, BATTERY_SS_AUTH_DATA_LEN * sizeof(u32), GFP_KERNEL);
	if (!bcdev->ss_auth_data)
		return -ENOMEM;

	bcdev->psy_list[PSY_TYPE_WLS].version =
		devm_kzalloc(&pdev->dev, MAX_STR_LEN, GFP_KERNEL);

	mutex_init(&bcdev->rw_lock);
	spin_lock_init(&bcdev->ack_lock);
	spin_lock_init(&bcdev->soc_lock);
	INIT_DELAYED_WORK(&bcdev->boot_soc_work, battery_soc_boot_work);
	bcdev->last_soc = -1;
	bcdev->boot_highest_soc = -1;
	bcdev->boot_counter_soc = -1;
	bcdev->applied_thermal_level = -EINVAL;
	init_completion(&bcdev->ack);
	init_completion(&bcdev->fw_buf_ack);
	init_completion(&bcdev->fw_update_ack);
	INIT_WORK(&bcdev->subsys_up_work, battery_chg_subsys_up_work);
	INIT_WORK(&bcdev->usb_type_work, battery_chg_update_usb_type_work);
	INIT_WORK(&bcdev->fb_notifier_work, battery_chg_fb_notifier_work);
	INIT_DELAYED_WORK(&bcdev->xm_prop_change_work, generate_xm_charge_uvent);
	INIT_DELAYED_WORK(&bcdev->charger_debug_info_print_work,
			  xm_charger_debug_info_print_work);

	atomic_set(&bcdev->state, PMIC_GLINK_STATE_UP);
	bcdev->dev = dev;

	client_data.id = MSG_OWNER_BC;
	client_data.name = "battery_charger";
	client_data.msg_cb = battery_chg_callback;
	client_data.priv = bcdev;
	client_data.state_cb = battery_chg_state_cb;

	bcdev->client = pmic_glink_register_client(dev, &client_data);
	if (IS_ERR(bcdev->client)) {
		rc = PTR_ERR(bcdev->client);
		if (rc != -EPROBE_DEFER)
			dev_err(dev, "Error in registering with pmic_glink %d\n",
				rc);
		return rc;
	}

	bcdev->initialized = true;
	bcdev->reboot_notifier.notifier_call = battery_chg_ship_mode;
	bcdev->reboot_notifier.priority = 255;
	register_reboot_notifier(&bcdev->reboot_notifier);

	/* register shutdown notifier to do something before shutdown */
	bcdev->shutdown_notifier.notifier_call = battery_chg_shutdown;
	bcdev->shutdown_notifier.priority = 255;
	register_reboot_notifier(&bcdev->shutdown_notifier);

	bcdev->fb_notifier.notifier_call = fb_notifier_callback;
	rc = mi_disp_register_client(&bcdev->fb_notifier);
	if (rc < 0) {
		dev_err(dev, "Failed to register disp notifier rc=%d\n", rc);
		goto error;
	}

	rc = battery_chg_parse_dt(bcdev);
	if (rc < 0) {
		dev_err(dev, "Failed to parse dt rc=%d\n", rc);
		goto error;
	}

	bcdev->restrict_fcc_ua = DEFAULT_RESTRICT_FCC_UA;
	platform_set_drvdata(pdev, bcdev);
	sbcdev = bcdev;
	bcdev->fake_soc = -EINVAL;
#ifdef CONFIG_QTI_BATTERY_TAOYAO_STOCK
	rc = taoyao_power_class_init(dev);
	if (rc < 0)
		goto error;
#endif
	rc = battery_chg_init_psy(bcdev);
	if (rc < 0)
		goto error;

	bcdev->battery_class.name = "qcom-battery";
	bcdev->battery_class.class_groups = battery_class_groups;
	rc = class_register(&bcdev->battery_class);
	if (rc < 0) {
		dev_err(dev, "Failed to create battery_class rc=%d\n", rc);
		goto error;
	}

	battery_chg_add_debugfs(bcdev);
	bcdev->notify_en = false;
	battery_chg_notify_enable(bcdev);
	device_init_wakeup(bcdev->dev, true);
	rc = register_extcon_conn_type(bcdev);
	if (rc < 0)
		dev_warn(dev, "Failed to register extcon rc=%d\n", rc);

	if (bcdev->connector_type == USB_CONNECTOR_TYPE_MICRO_USB) {
		bcdev->typec_class = qti_typec_class_init(bcdev->dev);
		if (IS_ERR_OR_NULL(bcdev->typec_class)) {
			rc = bcdev->typec_class ?
			     PTR_ERR(bcdev->typec_class) : -ENODEV;
			dev_err(dev, "Failed to init typec class err=%d\n", rc);
			bcdev->typec_class = NULL;
			goto error_class;
		}
	}

	schedule_work(&bcdev->usb_type_work);

	schedule_delayed_work(&bcdev->charger_debug_info_print_work, 5 * HZ);

	bcdev->slave_fg_verify_flag = false;
	bcdev->shutdown_delay_en = true;
	bcdev->reverse_chg_flag = 0;
	bcdev->hw_version_build = 0;

#if defined(CONFIG_BQ_FUEL_GAUGE)
	bcdev->hw_version_build = get_hw_id_value();
#endif

	if (bcdev->use_charge_counter_soc_calib &&
	    !bcdev->boot_stabilized && !delayed_work_pending(&bcdev->boot_soc_work))
		schedule_delayed_work(&bcdev->boot_soc_work, msecs_to_jiffies(1000));

#if !defined(CONFIG_MI_WIRELESS) && !defined(CONFIG_DUAL_FUEL_GAUGE) && defined(CONFIG_BQ2597X)
	BUILD_BUG_ON(XM_PROP_FASTCHGMODE != 62);
	BUILD_BUG_ON(XM_PROP_FB_BLANK_STATE != 73);
	BUILD_BUG_ON(XM_PROP_THERMAL_TEMP != 74);
	BUILD_BUG_ON(XM_PROP_FG1_RM != 79);
#endif

	dev_err(dev, "battery_chg_probe done\n");
	return 0;
error_class:
	device_init_wakeup(bcdev->dev, false);
	debugfs_remove_recursive(bcdev->debugfs_dir);
	class_unregister(&bcdev->battery_class);
error:
	WRITE_ONCE(bcdev->removing, true);
	WRITE_ONCE(bcdev->initialized, false);
	complete_all(&bcdev->ack);
	mi_disp_unregister_client(&bcdev->fb_notifier);
	unregister_reboot_notifier(&bcdev->shutdown_notifier);
#ifdef CONFIG_QTI_BATTERY_TAOYAO_STOCK
	cancel_work_sync(&bcdev->fb_notifier_work);
#endif
	pmic_glink_unregister_client(bcdev->client);
	unregister_reboot_notifier(&bcdev->reboot_notifier);
	battery_chg_cancel_all_works(bcdev);
	pmic_glink_unregister_client(bcdev->client);
	battery_chg_cancel_all_works(bcdev);
	sbcdev = NULL;
	return rc;
}

static int battery_chg_remove(struct platform_device *pdev)
{
	struct battery_chg_dev *bcdev = platform_get_drvdata(pdev);
	int rc;

	WRITE_ONCE(bcdev->removing, true);
	WRITE_ONCE(bcdev->initialized, false);
	complete_all(&bcdev->ack);
	device_init_wakeup(bcdev->dev, false);
	debugfs_remove_recursive(bcdev->debugfs_dir);
	class_unregister(&bcdev->battery_class);
	mi_disp_unregister_client(&bcdev->fb_notifier);
	unregister_reboot_notifier(&bcdev->shutdown_notifier);
#ifdef CONFIG_QTI_BATTERY_TAOYAO_STOCK
	cancel_work_sync(&bcdev->fb_notifier_work);
#endif
	unregister_reboot_notifier(&bcdev->reboot_notifier);
	qti_typec_class_deinit(bcdev->typec_class);
	battery_chg_cancel_all_works(bcdev);
	rc = pmic_glink_unregister_client(bcdev->client);
	battery_chg_cancel_all_works(bcdev);
	sbcdev = NULL;
	if (rc < 0) {
		pr_err("Error unregistering from pmic_glink, rc=%d\n", rc);
		return rc;
	}

	return 0;
}
static int chg_suspend(struct device *dev)
{
	pr_debug("chg suspend\n");
	return 0;
}

static int chg_resume(struct device *dev)
{
	pr_debug("chg resume\n");
	return 0;
}
static const struct of_device_id battery_chg_match_table[] = {
	{ .compatible = "qcom,battery-charger" },
	{},
};

static const struct dev_pm_ops chg_pm_ops = {
	.resume = chg_resume,
	.suspend	 = chg_suspend,
};

static struct platform_driver battery_chg_driver = {
	.driver = {
		.name = "qti_battery_charger",
		.of_match_table = battery_chg_match_table,
		.pm     = &chg_pm_ops,
	},
	.probe = battery_chg_probe,
	.remove = battery_chg_remove,
};
module_platform_driver(battery_chg_driver);


MODULE_DESCRIPTION("QTI Glink battery charger driver");
MODULE_LICENSE("GPL v2");

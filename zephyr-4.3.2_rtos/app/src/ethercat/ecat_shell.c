/*
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/shell/shell.h>

#include "ecat_drive.h"
#include "lan9252.h"
#include "ecat_lan9252.h"

static int cmd_ecat_status(const struct shell *sh, size_t argc, char **argv)
{
	struct ecat_lan9252_status status;
	int ret = ecat_lan9252_get_status(&status);

	ARG_UNUSED(argc);
	ARG_UNUSED(argv);
	if (ret != 0) {
		shell_print(sh, "EtherCAT service not started (%d)", ret);
		return ret;
	}
	shell_print(sh, "AL=%u AL-error=0x%04x fault=0x%04x configured=%u gate=%u error=%d",
		status.al_state, status.al_error, status.fault_code,
		status.configured, status.power_enabled, status.last_error);
	shell_print(sh, "SYNC0: missed=%u overruns=%u max-jitter=%u ns",
		status.missed_cycles, status.overruns, status.max_jitter_ns);
	return 0;
}

static int cmd_ecat_selftest(const struct shell *sh, size_t argc, char **argv)
{
	struct ecat_drive drive;
	uint8_t frame[ECAT_RXPDO_SIZE] = {
		0x06, 0x00, 8, 0,
		0, 0, 0, 0,
		0, 0, 0, 0,
		0, 0,
		0, 0,
	};
	struct ecat_txpdo txpdo;
	uint8_t tx_frame[ECAT_TXPDO_SIZE];

	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	ecat_drive_init(&drive);
	ecat_rxpdo_unpack(&drive.rxpdo, frame);
	ecat_drive_step(&drive, false);
	if (drive.cia402.state != ECAT_CIA402_READY_TO_SWITCH_ON) {
		shell_error(sh, "CiA402 shutdown transition failed");
		return -1;
	}

	drive.rxpdo.control_word = 0x0007U;
	ecat_drive_step(&drive, false);
	drive.rxpdo.control_word = 0x000FU;
	ecat_drive_step(&drive, false);
	if (drive.cia402.state != ECAT_CIA402_OPERATION_ENABLED) {
		shell_error(sh, "CiA402 enable operation transition failed");
		return -1;
	}
	txpdo = drive.txpdo;
	ecat_txpdo_pack(&txpdo, tx_frame);
	if (tx_frame[0] != 0x27U || tx_frame[1] != 0x00U) {
		shell_error(sh, "TxPDO pack failed");
		return -1;
	}

	/* OPERATION ENABLED 收到 0x0006 时必须回到 READY_TO_SWITCH_ON。 */
	drive.rxpdo.control_word = 0x0006U;
	ecat_drive_step(&drive, false);
	if (drive.cia402.state != ECAT_CIA402_READY_TO_SWITCH_ON) {
		shell_error(sh, "CiA402 0x0006 fallback failed");
		return -1;
	}

	/* 快速停机保持功率级许可，供 FOC 速度环执行受控减速。 */
	drive.rxpdo.control_word = 0x0007U;
	ecat_drive_step(&drive, false);
	drive.rxpdo.control_word = 0x000FU;
	ecat_drive_step(&drive, false);
	drive.rxpdo.control_word = 0x0002U;
	ecat_drive_step(&drive, false);
	if (drive.cia402.state != ECAT_CIA402_QUICK_STOP_ACTIVE ||
	    !drive.cia402_output.power_stage_enabled) {
		shell_error(sh, "CiA402 quick stop failed");
		return -1;
	}

	/* 故障复位必须是 Bit7 上升沿，连续保持 Bit7 不能重复复位。 */
	ecat_cia402_force_fault(&drive.cia402, ECAT_CIA402_ERR_OVERCURRENT);
	drive.rxpdo.control_word = ECAT_CIA402_CW_FAULT_RESET;
	ecat_drive_step(&drive, false);
	if (drive.cia402.state != ECAT_CIA402_SWITCH_ON_DISABLED) {
		shell_error(sh, "CiA402 fault reset rising edge failed");
		return -1;
	}
	ecat_cia402_force_fault(&drive.cia402, ECAT_CIA402_ERR_OVERCURRENT);
	ecat_drive_step(&drive, false);
	if (drive.cia402.state != ECAT_CIA402_FAULT) {
		shell_error(sh, "CiA402 held fault reset was accepted");
		return -1;
	}

	shell_print(sh, "EtherCAT application layer self-test: PASS");
	return 0;
}

static int cmd_ecat_lan9252(const struct shell *sh, size_t argc, char **argv)
{
	struct lan9252_status status;
	int ret;

	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	ret = lan9252_init();
	if (ret != 0) {
		shell_error(sh, "LAN9252 init failed: %d", ret);
		return ret;
	}

	ret = lan9252_get_status(&status);
	if (ret != 0) {
		shell_error(sh, "LAN9252 status read failed: %d", ret);
		return ret;
	}

	shell_print(sh,
		"LAN9252 ready: BYTE_TEST=0x%08x ID_REV=0x%08x HW_CFG=0x%08x",
		status.byte_test, status.id_revision, status.hardware_config);
	shell_print(sh,
		"AL: event=0x%04x status=0x%02x code=0x%04x",
		status.al_event, status.al_status, status.al_status_code);
	return 0;
}

SHELL_STATIC_SUBCMD_SET_CREATE(ecat_cmds,
	SHELL_CMD(status, NULL, "Show EtherCAT faults and synchronization diagnostics", cmd_ecat_status),
	SHELL_CMD(selftest, NULL, "Test CiA402/PDO layer", cmd_ecat_selftest),
	SHELL_CMD(lan9252, NULL, "Probe LAN9252 SPI ESC", cmd_ecat_lan9252),
	SHELL_SUBCMD_SET_END);

SHELL_CMD_REGISTER(ecat, &ecat_cmds, "EtherCAT slave commands", NULL);

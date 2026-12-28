/* SPDX-License-Identifier: Apache-2.0 */
#include <errno.h>
#include <zephyr/storage/flash_map.h>
#include <zephyr/kernel.h>
#include <zephyr/init.h>
#include <zephyr/drivers/watchdog.h>
#include <bootutil/boot_hooks.h>
#include "ecat_ota_image.h"
#include "ota_trust.h"

#if CONFIG_APP_ECAT_OTA_LAYOUT_ID == 0x00020001
BUILD_ASSERT(FIXED_PARTITION_OFFSET(slot0_partition) == 0x20000 &&
	FIXED_PARTITION_SIZE(slot0_partition) == 0x40000 &&
	FIXED_PARTITION_OFFSET(slot1_partition) == 0x60000 &&
	FIXED_PARTITION_SIZE(slot1_partition) == 0x40000 &&
	FIXED_PARTITION_OFFSET(scratch_partition) == 0xa0000 &&
	FIXED_PARTITION_OFFSET(ota_journal0) == 0xc0000 &&
	FIXED_PARTITION_OFFSET(ota_journal1) == 0xe0000, "Bootloader durable map mismatch");
#else
BUILD_ASSERT(CONFIG_APP_ECAT_OTA_LAYOUT_ID == 0 &&
	FIXED_PARTITION_SIZE(slot0_partition) == 0x60000 &&
	FIXED_PARTITION_OFFSET(slot1_partition) == 0x80000, "Bootloader legacy map mismatch");
#endif

/* 先安装明确的超时，再由 MCUboot 原生 SETUP/FEED 宏启动和喂狗。 */
static int setup_watchdog(void)
{
	const struct device *watchdog = DEVICE_DT_GET(DT_ALIAS(watchdog0));
	struct wdt_timeout_cfg timeout = {.window = {.min = 0, .max = 16000},
		.flags = WDT_FLAG_RESET_SOC};

	if (!device_is_ready(watchdog) || wdt_install_timeout(watchdog, &timeout) < 0) {
		k_panic();
	}
	return 0;
}
SYS_INIT(setup_watchdog, APPLICATION, 0);

static int read_image(void *context, uint32_t offset, void *data, size_t length)
{
	const struct flash_area *area = context;

	if (offset > area->fa_size || length > area->fa_size - offset) {
		return -EFBIG;
	}
	return flash_area_read(area, offset, data, length);
}

fih_ret boot_image_check_hook(int image_index, int slot)
{
	const struct flash_area *area;
	struct ecat_ota_image_info info;
	uint32_t length, signed_length;

	if (ecat_ota_trust_policy.layout != CONFIG_APP_ECAT_OTA_LAYOUT_ID) {
		FIH_RET(FIH_FAILURE);
	}

	if (image_index != 0 || (slot != 0 && slot != 1)) {
		FIH_RET(FIH_FAILURE);
	}
	int id = slot == 0 ? FIXED_PARTITION_ID(slot0_partition) : FIXED_PARTITION_ID(slot1_partition);
	int ret = flash_area_open(id, &area);

	if (ret != 0) {
		FIH_RET(FIH_FAILURE);
	}
	struct ecat_ota_image_ops ops = {.read = read_image, .context = (void *)area};

	ret = area->fa_size <= 4096 ? -EFBIG :
		ecat_ota_image_extent(&ops, area->fa_size - 4096, &length);
	if (ret == 0) {
		ret = ecat_ota_image_check_policy(&ops, &ecat_ota_trust_policy,
			length, &info, &signed_length);
	}
	flash_area_close(area);
	if (ret != 0) {
		FIH_RET(FIH_FAILURE);
	}
	/* 兼容性通过后必须继续 MCUboot 原生摘要和签名校验，绝不返回 FIH_SUCCESS。 */
	FIH_RET(FIH_BOOT_HOOK_REGULAR);
}

/* 开启 IMAGE_ACCESS_HOOKS 后其余入口也需提供，全部保留 MCUboot 原生行为。 */
int boot_read_image_header_hook(int image, int slot, struct image_header *header)
{
	(void)image; (void)slot; (void)header;
	return BOOT_HOOK_REGULAR;
}
int boot_perform_update_hook(int image, struct image_header *header, const struct flash_area *area)
{
	(void)image; (void)header; (void)area;
	return BOOT_HOOK_REGULAR;
}
int boot_read_swap_state_primary_slot_hook(int image, struct boot_swap_state *state)
{
	(void)image; (void)state;
	return BOOT_HOOK_REGULAR;
}
int boot_copy_region_post_hook(int image, const struct flash_area *area, size_t size)
{
	(void)image; (void)area; (void)size;
	return 0;
}

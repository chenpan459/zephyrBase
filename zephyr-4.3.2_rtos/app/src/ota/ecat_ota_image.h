/* SPDX-License-Identifier: Apache-2.0 */
#ifndef APP_ECAT_OTA_IMAGE_H_
#define APP_ECAT_OTA_IMAGE_H_
#include <stddef.h>
#include <stdint.h>

#define ECAT_OTA_DIGEST_SIZE 32U
#define ECAT_OTA_POLICY_TLV 0x00a0U

struct ecat_ota_policy {
	uint32_t vendor, product, hardware, boot_version, parameter_abi, security_floor;
	uint32_t layout; /* 0 为旧 384 KiB 布局；持久化布局须由签名元数据明确绑定。 */
	/* SEC1 未压缩 P-256 公钥，以及对应 SPKI DER 的 SHA-256。不含私钥。 */
	uint8_t public_key[65], key_hash[32];
};
struct ecat_ota_image_info {
	uint8_t digest[32];
	uint32_t version_major, version_minor, version_revision, version_build, security_counter;
};
struct ecat_ota_image_ops {
	int (*read)(void *context, uint32_t offset, void *data, size_t length);
	int (*hash)(void *context, uint32_t length, uint8_t digest[32]);
	int (*verify)(void *context, const uint8_t digest[32],
		      const uint8_t *signature, size_t length);
	void *context;
};
/* 仅支持普通、无填充的 MCUboot ECDSA-P256/SHA-256 signed.bin。
 * 先验证边界和受保护的产品策略，再校验摘要及可信公钥签名。
 */
int ecat_ota_image_validate(const struct ecat_ota_image_ops *ops,
	const struct ecat_ota_policy *policy, uint32_t length,
	struct ecat_ota_image_info *info);
/* 只检查格式和兼容策略，不声明签名有效。引导钩子成功后仍须正常验签。 */
int ecat_ota_image_check_policy(const struct ecat_ota_image_ops *ops,
	const struct ecat_ota_policy *policy, uint32_t length,
	struct ecat_ota_image_info *info, uint32_t *signed_length);
int ecat_ota_image_extent(const struct ecat_ota_image_ops *ops,
			 uint32_t capacity, uint32_t *length);
#endif

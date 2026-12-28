/* SPDX-License-Identifier: Apache-2.0 */
#include "ecat_ota_image.h"
#include <errno.h>
#include <stdbool.h>
#include <string.h>

static uint16_t u16(const uint8_t *p)
{
	return p[0] | ((uint16_t)p[1] << 8);
}
static uint32_t u32(const uint8_t *p)
{
	return u16(p) | ((uint32_t)u16(p + 2) << 16);
}

int ecat_ota_image_extent(const struct ecat_ota_image_ops *o, uint32_t capacity, uint32_t *length)
{
	uint8_t header[32], tlv[4];

	if (o == NULL || o->read == NULL || length == NULL || capacity < 40) {
		return -EINVAL;
	}
	int ret = o->read(o->context, 0, header, 32);

	if (ret != 0) {
		return ret;
	}
	uint32_t head = u16(header + 8), prot = u16(header + 10), body = u32(header + 12);

	if (head > capacity || body > capacity - head || prot > capacity - head - body ||
	    capacity - head - body - prot < 4) {
		return -EBADMSG;
	}
	uint32_t end = head + body + prot;

	ret = o->read(o->context, end, tlv, 4);
	if (ret != 0) {
		return ret;
	}
	uint32_t size = u16(tlv + 2);

	if (u16(tlv) != 0x6907 || size < 4 || size > capacity - end) {
		return -EBADMSG;
	}
	*length = end + size;
	return 0;
}

int ecat_ota_image_check_policy(const struct ecat_ota_image_ops *o,
	const struct ecat_ota_policy *p, uint32_t length, struct ecat_ota_image_info *info,
	uint32_t *signed_length)
{
	uint8_t header[32], entry[4], value[72];
	struct ecat_ota_image_info checked = {0};
	bool policy_seen = false, counter_seen = false;
	uint32_t offset, signed_end, security_counter = 0;
	int ret;

	if (o == NULL || p == NULL || info == NULL || signed_length == NULL ||
	    o->read == NULL || length < 40 ||
	    p->vendor == 0 || p->product == 0) {
		return -EINVAL;
	}
	ret = o->read(o->context, 0, header, sizeof(header));
	if (ret != 0) {
		return ret;
	}
	uint32_t hdr_size = u16(header + 8), prot_size = u16(header + 10);
	uint32_t body_size = u32(header + 12);

	if (u32(header) != 0x96f3b83dU || u32(header + 4) != 0 ||
	    u32(header + 16) != 0 || hdr_size < 32 || hdr_size > 4096 ||
	    body_size == 0 || hdr_size > length || body_size > length - hdr_size ||
	    prot_size < 4 || prot_size > length - hdr_size - body_size) {
		return -EBADMSG;
	}
	checked.version_major = header[20];
	checked.version_minor = header[21];
	checked.version_revision = u16(header + 22);
	checked.version_build = u32(header + 24);
	offset = hdr_size + body_size;
	signed_end = offset + prot_size;
	ret = o->read(o->context, offset, entry, 4);
	if (ret != 0) {
		return ret;
	}
	if (u16(entry) != 0x6908 || u16(entry + 2) != prot_size) {
		return -EBADMSG;
	}
	offset += 4;
	while (offset < signed_end) {
		if (signed_end - offset < 4 ||
		    (ret = o->read(o->context, offset, entry, 4)) != 0) {
			return signed_end - offset < 4 ? -EBADMSG : ret;
		}
		uint16_t type = u16(entry), size = u16(entry + 2);

		offset += 4;
		if (size > signed_end - offset || size > sizeof(value)) {
			return -EBADMSG;
		}
		ret = o->read(o->context, offset, value, size);
		if (ret != 0) {
			return ret;
		}
		if (type == ECAT_OTA_POLICY_TLV && !policy_seen && (size == 32 || size == 36)) {
			policy_seen = true;
			if (memcmp(value, "ECAT", 4) != 0 || u16(value + 4) != (size == 32 ? 1 : 2) ||
			    u16(value + 6) != size || u32(value + 8) != p->vendor ||
			    u32(value + 12) != p->product || u32(value + 16) != p->hardware ||
			    u32(value + 20) > p->boot_version ||
			    u32(value + 28) != p->parameter_abi ||
			    (size == 32 ? 0 : u32(value + 32)) != p->layout) {
				return -EXDEV;
			}
			checked.security_counter = u32(value + 24);
		} else if (type == 0x50 && !counter_seen && size == 4) {
			counter_seen = true;
			security_counter = u32(value);
		} else {
			/* 明确拒绝未支持或重复的策略字段，避免两种解释。 */
			return -ENOTSUP;
		}
		offset += size;
	}
	if (!policy_seen || !counter_seen || security_counter != checked.security_counter ||
	    security_counter < p->security_floor || length - signed_end < 4) {
		return -EACCES;
	}
	*info = checked;
	*signed_length = signed_end;
	return 0;
}

int ecat_ota_image_validate(const struct ecat_ota_image_ops *o,
	const struct ecat_ota_policy *p, uint32_t length, struct ecat_ota_image_info *info)
{
	uint8_t entry[4], value[72], expected[32], actual[32], signature[72];
	struct ecat_ota_image_info checked;
	bool hash_seen = false, key_seen = false, signature_seen = false;
	size_t signature_length = 0;
	uint32_t offset, end, signed_end;

	if (o == NULL || o->hash == NULL || o->verify == NULL || info == NULL) {
		return -EINVAL;
	}
	int ret = ecat_ota_image_check_policy(o, p, length, &checked, &signed_end);

	if (ret != 0) {
		return ret;
	}
	ret = o->read(o->context, signed_end, entry, 4);
	if (ret != 0) {
		return ret;
	}
	uint32_t tlv_size = u16(entry + 2);

	if (u16(entry) != 0x6907 || tlv_size < 4 || tlv_size != length - signed_end) {
		return -EBADMSG;
	}
	offset = signed_end + 4;
	end = length;
	while (offset < end) {
		if (end - offset < 4 || (ret = o->read(o->context, offset, entry, 4)) != 0) {
			return end - offset < 4 ? -EBADMSG : ret;
		}
		uint16_t type = u16(entry), size = u16(entry + 2);

		offset += 4;
		if (size > end - offset || size > sizeof(value)) {
			return -EBADMSG;
		}
		ret = o->read(o->context, offset, value, size);
		if (ret != 0) {
			return ret;
		}
		if (type == 0x10 && !hash_seen && size == 32) {
			hash_seen = true;
			memcpy(expected, value, 32);
		} else if (type == 0x01 && !key_seen && size == 32) {
			key_seen = true;
			if (memcmp(value, p->key_hash, 32) != 0) {
				return -EACCES;
			}
		} else if (type == 0x22 && !signature_seen && size >= 8 && size <= 72) {
			signature_seen = true;
			signature_length = size;
			memcpy(signature, value, size);
		} else {
			return -ENOTSUP;
		}
		offset += size;
	}
	if (!hash_seen || !key_seen || !signature_seen) {
		return -EACCES;
	}
	ret = o->hash(o->context, signed_end, actual);
	if (ret != 0) {
		return ret;
	}
	if (memcmp(actual, expected, 32) != 0) {
		return -EBADMSG;
	}
	ret = o->verify(o->context, actual, signature, signature_length);
	if (ret != 0) {
		return ret;
	}
	memcpy(checked.digest, actual, 32);
	*info = checked;
	return 0;
}

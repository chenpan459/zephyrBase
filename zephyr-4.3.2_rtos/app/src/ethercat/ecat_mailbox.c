/* SPDX-License-Identifier: Apache-2.0 */
#include "ecat_mailbox.h"
#include "ecat_od.h"

#include <errno.h>
#include <string.h>

static uint16_t u16(const uint8_t *p)
{
	return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t u32(const uint8_t *p)
{
	return u16(p) | ((uint32_t)u16(p + 2) << 16);
}

static void put16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
}

static void put32(uint8_t *p, uint32_t v)
{
	put16(p, (uint16_t)v);
	put16(p + 2, (uint16_t)(v >> 16));
}

static void foe_close(struct ecat_mailbox *m, bool commit)
{
	if (m->foe_open && m->ops.file_finish != NULL) {
		(void)m->ops.file_finish(m->ops.context, commit);
	}
	m->foe_open = false;
	m->foe_deferred = false;
}

void ecat_mailbox_init(struct ecat_mailbox *m, struct ecat_drive *drive,
			const struct ecat_mailbox_ops *ops)
{
	memset(m, 0, sizeof(*m));
	m->drive = drive;
	if (ops != NULL) {
		m->ops = *ops;
	}
}

void ecat_mailbox_reset(struct ecat_mailbox *m)
{
	foe_close(m, false);
	m->pending = 0;
	m->sent_valid = false;
	m->last_read_valid = false;
	m->repeat_active = false;
	m->repeat_disabled = false;
	m->repeat_preparing = false;
	m->sdo_active = false;
	m->sdo_expired = false;
	m->info_pending = false;
	m->previous_request_length = 0;
	m->previous_response_length = 0;
	m->foe_reply_length = 0;
	m->foe_request_length = 0;
	m->foe_data_written = false;
	m->foe_commit_pending = false;
	m->sent_file_commit = false;
	m->last_read_file_commit = false;
	m->eoe_receiving = false;
	m->eoe_tx_length = 0;
}

static int sdo_abort(uint8_t *out, const uint8_t *sdo, uint32_t code)
{
	put16(out, 0x3000);
	out[2] = 0x80;
	memcpy(out + 3, sdo + 1, 3);
	put32(out + 6, code);
	return 10;
}

static bool writable(uint16_t index)
{
	return index == 0x1003 || index == 0x6040 || index == 0x6060 || index == 0x607a ||
	       index == 0x60ff || index == 0x6071 || index == 0x6072 ||
	       index == 0x605a || index == 0x6065 || index == 0x6066 ||
	       index == 0x6067 || index == 0x6068 ||
	       index == 0x6081 || index == 0x6083 || index == 0x6084 ||
	       index == 0x6085 || index == 0x6087 || index == 0x1c32 || index == 0x1c33;
}

static int dictionary_read(struct ecat_mailbox *m, uint16_t index, uint8_t sub,
			   void *data, size_t *length)
{
	int ret = -ENOENT;
	size_t capacity = *length;

	if (m->ops.sdo_read != NULL) {
		ret = m->ops.sdo_read(m->ops.context, index, sub, data, length);
	}
	if (ret == -ENOENT) {
		*length = capacity;
	}
	return ret == -ENOENT ?
		ecat_drive_sdo_read(m->drive, index, sub, data, length) : ret;
}

static int dictionary_write(struct ecat_mailbox *m, uint16_t index, uint8_t sub,
			    const void *data, size_t length)
{
	int ret = -ENOENT;

	if (m->ops.sdo_write != NULL) {
		ret = m->ops.sdo_write(m->ops.context, index, sub, data, length);
	}
	return ret == -ENOENT ?
		ecat_drive_sdo_write(m->drive, index, sub, data, length) : ret;
}

static int session_abort(struct ecat_mailbox *m, uint8_t *out, uint32_t code)
{
	uint8_t sdo[4] = {0};

	put16(sdo + 1, m->sdo_index);
	sdo[3] = m->sdo_subindex;
	m->sdo_active = false;
	return sdo_abort(out, sdo, code);
}

static uint32_t write_error_code(struct ecat_mailbox *m, uint16_t index,
				 uint8_t sub, int error)
{
	if (error == -EACCES || error == -EPERM) {
		return 0x06010002;
	}
	if (error == -ERANGE) {
		return 0x06090030;
	}
	if (error == -EBUSY) {
		return 0x08000022;
	}
	if (error == -ENOENT) {
		size_t length = sizeof(m->sdo_data);
		int ret = dictionary_read(m, index, sub, m->sdo_data, &length);

		return ret == 0 ? 0x06010002 :
			ret == -ENOENT ? 0x06020000 : 0x06090011;
	}
	return sub != 0 ? 0x06090011 : 0x06070010;
}

static int sdo_segment(struct ecat_mailbox *m, const uint8_t *s, size_t n,
		       uint8_t *out)
{
	bool upload = (s[0] >> 5) == 3;
	uint8_t toggle = s[0] & 0x10U;

	if (!m->sdo_active || upload != m->sdo_upload) {
		return session_abort(m, out, m->sdo_expired ? 0x05040000 : 0x05040001);
	}
	if (toggle != m->sdo_toggle) {
		return session_abort(m, out, 0x05030000);
	}
	m->sdo_activity_ms = m->now_ms;
	put16(out, 0x3000);
	if (upload) {
		if ((s[0] & 0xefU) != 0x60U) {
			return session_abort(m, out, 0x05040001);
		}
		size_t capacity = m->tx_size >= 16 ? m->tx_size - 9U : 7U;
		size_t count = m->sdo_length - m->sdo_offset;
		bool last = count <= capacity;

		if (!last) {
			count = capacity;
		}
		out[2] = toggle | (last ? 1U : 0U);
		if (count < 7) {
			out[2] |= (uint8_t)((7U - count) << 1);
		}
		memcpy(out + 3, m->sdo_data + m->sdo_offset, count);
		m->sdo_offset += count;
		m->sdo_active = !last;
		m->sdo_toggle ^= 0x10;
		return (int)(3 + (count < 7 ? 7 : count));
	}
	size_t count = n - 1U;
	size_t unused = (s[0] >> 1) & 7U;
	bool last = (s[0] & 1U) != 0U;

	if ((!last && unused != 0) || (unused != 0 && count != 7) ||
	    count < unused) {
		return session_abort(m, out, 0x05040001);
	}
	count -= unused;
	if (count > m->sdo_length - m->sdo_offset || (!last && count == 0)) {
		return session_abort(m, out, 0x06070010);
	}
	memcpy(m->sdo_data + m->sdo_offset, s + 1, count);
	m->sdo_offset += count;
	if (last) {
		if (m->sdo_offset != m->sdo_length) {
			return session_abort(m, out, 0x06070010);
		}
		int ret = dictionary_write(m, m->sdo_index, m->sdo_subindex,
					   m->sdo_data, m->sdo_length);

		if (ret != 0) {
			return session_abort(m, out,
				write_error_code(m, m->sdo_index, m->sdo_subindex, ret));
		}
		m->sdo_active = false;
	}
	out[2] = 0x20U | toggle;
	m->sdo_toggle ^= 0x10;
	return 10;
}

static int info_fragment(struct ecat_mailbox *m, uint8_t *out)
{
	size_t capacity = m->tx_size >= 16 ? m->tx_size - 12U : ECAT_MBX_MAX - 12U;
	size_t remaining = m->info_length - m->info_offset;
	size_t count = remaining < capacity ? remaining : capacity;
	size_t left = remaining - count;

	put16(out, 0x8000);
	out[2] = m->info_opcode | (left != 0 ? 0x80U : 0U);
	out[3] = 0;
	put16(out + 4, (uint16_t)((left + capacity - 1) / capacity));
	memcpy(out + 6, m->info_data + m->info_offset, count);
	m->info_offset += count;
	m->info_pending = left != 0;
	return (int)(count + 6);
}

static int info_error(uint8_t *out, uint32_t code)
{
	put16(out, 0x8000);
	out[2] = 7;
	out[3] = 0;
	put16(out + 4, 0);
	put32(out + 6, code);
	return 10;
}

static bool in_list(const struct ecat_od_object *o, uint16_t list)
{
	/* 未实现非易失参数保存，因此 backup/settings 列表为空。 */
	return list == 1 || (list == 2 && (o->access & 0x40U) != 0) ||
		(list == 3 && (o->access & 0x80U) != 0);
}

static int coe_info(struct ecat_mailbox *m, const uint8_t *in, size_t n, uint8_t *out)
{
	if (n < 8 || (in[2] & 0x80U) != 0 || u16(in + 4) != 0) {
		return info_error(out, 0x05040001);
	}
	m->info_pending = false;
	m->info_offset = m->info_length = 0;
	if (in[2] == 1) {
		uint16_t list = u16(in + 6);
		size_t count;
		const struct ecat_od_object *objects = ecat_od_objects(&count);

		if (list > 5) {
			return info_error(out, 0x06090030);
		}
		put16(m->info_data, list);
		m->info_length = 2;
		if (list == 0) {
			for (uint16_t l = 1; l <= 5; l++) {
				uint16_t total = 0;

				for (size_t i = 0; i < count; i++) {
					total += in_list(&objects[i], l) ? 1 : 0;
				}
				put16(m->info_data + m->info_length, total);
				m->info_length += 2;
			}
		} else {
			for (size_t i = 0; i < count; i++) {
				if (in_list(&objects[i], list)) {
					put16(m->info_data + m->info_length, objects[i].index);
					m->info_length += 2;
				}
			}
		}
		m->info_opcode = 2;
	} else if (in[2] == 3 || in[2] == 5) {
		uint16_t index = u16(in + 6);
		const struct ecat_od_object *o = ecat_od_find(index);

		if (o == NULL) {
			return info_error(out, 0x06020000);
		}
		put16(m->info_data, index);
		if (in[2] == 3) {
			put16(m->info_data + 2, o->type);
			m->info_data[4] = o->max_subindex;
			m->info_data[5] = o->code;
			m->info_length = 6;
			m->info_opcode = 4;
		} else {
			if (n < 10) {
				return info_error(out, 0x05040001);
			}
			uint16_t type, bits, access;
			const char *name;

			if (ecat_od_entry(index, in[8], &type, &bits, &access, &name) != 0) {
				return info_error(out, 0x06090011);
			}
			m->info_data[2] = in[8];
			m->info_data[3] = 0; /* 不附加可选单位/默认值/上下限。 */
			put16(m->info_data + 4, type);
			put16(m->info_data + 6, bits);
			put16(m->info_data + 8, access);
			m->info_length = 10;
			m->info_opcode = 6;
		}
		size_t length = strlen(o->name);

		memcpy(m->info_data + m->info_length, o->name, length);
		m->info_length += length;
	} else {
		return info_error(out, 0x05040001);
	}
	return info_fragment(m, out);
}

static int coe(struct ecat_mailbox *m, const uint8_t *in, size_t n,
	       uint8_t *out)
{
	if (n < 3) {
		return -EMSGSIZE;
	}
	if ((u16(in) >> 12) == 8) {
		return coe_info(m, in, n, out);
	}
	if ((u16(in) >> 12) != 2) {
		return -ENOTSUP;
	}
	const uint8_t *s = in + 2;
	if ((s[0] >> 5) == 0 || (s[0] >> 5) == 3) {
		return sdo_segment(m, s, n - 2, out);
	}
	if (n < 10) {
		return -EMSGSIZE;
	}
	uint16_t index = u16(s + 1);
	uint8_t sub = s[3];
	size_t size = sizeof(m->sdo_data);
	uint8_t *value = m->sdo_data;
	int ret;

	if (s[0] == 0x80) {
		m->sdo_active = false;
		return 0; /* 客户端中止不再回复。 */
	}
	m->sdo_active = false;
	m->sdo_expired = false;
	if ((s[0] & 0x10U) != 0U) {
		return sdo_abort(out, s, 0x06010000);
	}
	if (s[0] == 0x40) {
		memset(value, 0, sizeof(m->sdo_data));
		ret = dictionary_read(m, index, sub, value, &size);
		if (ret != 0) {
			return sdo_abort(out, s, ret == -ENOENT ?
					 0x06020000 : 0x06090011);
		}
		put16(out, 0x3000);
		if (size > sizeof(m->sdo_data)) {
			return sdo_abort(out, s, 0x05040005);
		}
		if (size > 4 || size == 0) {
			size_t capacity = m->tx_size >= 16 ? m->tx_size - 16U :
				ECAT_MBX_MAX - 16U;
			size_t count = size < capacity ? size : capacity;

			out[2] = 0x41;
			memcpy(out + 3, s + 1, 3);
			put32(out + 6, (uint32_t)size);
			memcpy(out + 10, value, count);
			m->sdo_active = count < size;
			m->sdo_upload = true;
			m->sdo_index = index;
			m->sdo_subindex = sub;
			m->sdo_length = size;
			m->sdo_offset = count;
			m->sdo_toggle = 0;
			m->sdo_activity_ms = m->now_ms;
			return (int)(count + 10);
		}
		out[2] = (uint8_t)(0x43U | ((4U - size) << 2));
		memcpy(out + 3, s + 1, 3);
		memcpy(out + 6, value, 4);
		return 10;
	}
	if ((s[0] >> 5) != 1) {
		return sdo_abort(out, s, 0x05040001);
	}
	if (!writable(index) && m->ops.sdo_write == NULL) {
		ret = dictionary_read(m, index, sub, value, &size);
		return sdo_abort(out, s, ret == -ENOENT ?
				 0x06020000 : 0x06010002);
	}
	if ((s[0] & 2U) != 0U) {
		size = (s[0] & 1U) != 0U ? 4U - ((s[0] >> 2) & 3U) : 4U;
	} else {
		/* CoE normal download: 长度字段之后为邮箱内实际数据。 */
		if ((s[0] & 1U) == 0U || u32(s + 4) > sizeof(m->sdo_data)) {
			return sdo_abort(out, s, 0x06070010);
		}
		size = u32(s + 4);
		if (n - 10U > size) {
			return sdo_abort(out, s, 0x06070010);
		}
		if (size > n - 10U) {
			m->sdo_active = true;
			m->sdo_upload = false;
			m->sdo_index = index;
			m->sdo_subindex = sub;
			m->sdo_length = size;
			m->sdo_offset = n - 10U;
			m->sdo_toggle = 0;
			m->sdo_activity_ms = m->now_ms;
			memcpy(value, s + 8, m->sdo_offset);
			put16(out, 0x3000);
			out[2] = 0x60;
			memcpy(out + 3, s + 1, 3);
			return 10;
		}
		s += 4;
	}
	ret = dictionary_write(m, index, sub, s + 4, size);
	if (ret != 0) {
		return sdo_abort(out, in + 2, write_error_code(m, index, sub, ret));
	}
	put16(out, 0x3000);
	out[2] = 0x60;
	memcpy(out + 3, in + 3, 3);
	memset(out + 6, 0, 4);
	return 10;
}

static int foe_error(struct ecat_mailbox *m, uint8_t *out, uint32_t code)
{
	foe_close(m, false);
	m->foe_commit_pending = false;
	put16(out, 5);
	put32(out + 2, code);
	/* 错误也必须进入 FoE 重传缓存，不能重放上一个 DATA 的旧 ACK。 */
	memcpy(m->foe_reply, out, 6);
	m->foe_reply_length = 6;
	return 6;
}

static int foe_read_next(struct ecat_mailbox *m, uint8_t *out)
{
	size_t count = 0;
	size_t capacity = m->tx_size - 12U;
	int ret = m->ops.file_read(m->ops.context, m->foe_offset,
				  out + 6, capacity, &count);

	if (ret != 0 || count > capacity || count > UINT32_MAX - m->foe_offset) {
		return foe_error(m, out, 0x8000);
	}
	m->foe_packet++;
	m->foe_offset += (uint32_t)count;
	m->foe_last = count < capacity;
	put16(out, 3);
	put32(out + 2, m->foe_packet);
	return (int)(count + 6);
}

/* 后端 -EAGAIN 表示尚未接纳，延迟 ACK 并在 poll 重试，禁止重复写 Flash。 */
static int foe_write_pending(struct ecat_mailbox *m, uint8_t *out)
{
	size_t count = m->foe_request_length - 6;
	int ret;

	if (!m->foe_data_written) {
		ret = m->ops.file_write(m->ops.context, m->foe_offset,
			m->foe_request + 6, count);
		if (ret == -EAGAIN) {
			m->foe_deferred = true;
			return 0;
		}
		if (ret != 0) {
			return foe_error(m, out, 0x8003);
		}
		m->foe_offset += (uint32_t)count;
		m->foe_data_written = true;
	}
	if (count < m->foe_chunk) {
		ret = m->ops.file_finish(m->ops.context, true);
		if (ret == -EAGAIN) {
			m->foe_deferred = true;
			return 0;
		}
		if (ret != 0) {
			return foe_error(m, out, 0x8003);
		}
		m->foe_open = false;
		m->foe_commit_pending = true;
	}
	m->foe_deferred = false;
	put16(out, 4);
	put32(out + 2, m->foe_packet);
	memcpy(m->foe_reply, out, 6);
	m->foe_reply_length = 6;
	return 6;
}

static int foe(struct ecat_mailbox *m, const uint8_t *in, size_t n,
	       uint8_t *out)
{
	if (n < 6 || m->tx_size < 32 || m->rx_size < 32) {
		return -EMSGSIZE;
	}
	uint16_t opcode = u16(in);
	uint32_t number = u32(in + 2);
	int ret;

	m->foe_activity_ms = m->now_ms;
	if (opcode == 5) {
		foe_close(m, false);
		return 0;
	}
	if (m->foe_deferred) {
		if (n == m->foe_request_length && memcmp(in, m->foe_request, n) == 0) {
			return 0;
		}
		return foe_error(m, out, 0x8005);
	}
	if (opcode == 1 || opcode == 2) {
		char name[ECAT_MBX_MAX];
		size_t len = n - 6;

		if (len == 0 || len >= sizeof(name) || m->foe_open) {
			return foe_error(m, out, 0x8004);
		}
		memcpy(name, in + 6, len);
		name[len] = '\0';
		if (m->ops.file_open == NULL || m->ops.file_finish == NULL ||
		    (opcode == 1 && m->ops.file_read == NULL) ||
		    (opcode == 2 && m->ops.file_write == NULL)) {
			return foe_error(m, out, 0x8002);
		}
		/* 密码、文件名白名单和访问权限由文件后端判断。 */
		if (m->ops.file_open(m->ops.context, name, opcode == 2, number) != 0) {
			return foe_error(m, out, 0x8002);
		}
		m->foe_open = true;
		m->foe_write = opcode == 2;
		m->foe_packet = 0;
		m->foe_request_length = 0;
		m->foe_offset = 0;
		m->foe_chunk = m->rx_size - 12U;
		if (opcode == 1) {
			ret = foe_read_next(m, out);
		} else {
			put16(out, 4);
			put32(out + 2, 0);
			ret = 6;
		}
	} else if (opcode == 5) {
		foe_close(m, false);
		return 0;
	} else if (m->foe_write && opcode == 3) {
		if (number == m->foe_packet && number != 0 &&
		    n == m->foe_request_length &&
		    memcmp(in, m->foe_request, n) == 0) {
			memcpy(out, m->foe_reply, m->foe_reply_length);
			return (int)m->foe_reply_length;
		}
		if (!m->foe_open || number != m->foe_packet + 1 || n - 6 > m->foe_chunk ||
		    n - 6 > UINT32_MAX - m->foe_offset) {
			return foe_error(m, out, 0x8005);
		}
		/* 先记录本次有效包，后端失败时重发同一错误而不是旧 ACK。 */
		m->foe_packet = number;
		memcpy(m->foe_request, in, n);
		m->foe_request_length = n;
		m->foe_data_written = false;
		ret = foe_write_pending(m, out);
	} else if (m->foe_open && !m->foe_write && opcode == 4) {
		if (m->foe_packet > 0 && number == m->foe_packet - 1) {
			memcpy(out, m->foe_reply, m->foe_reply_length);
			return (int)m->foe_reply_length;
		}
		if (number != m->foe_packet) {
			return foe_error(m, out, 0x8005);
		}
		if (m->foe_last) {
			foe_close(m, true);
			return 0;
		}
		ret = foe_read_next(m, out);
	} else {
		return foe_error(m, out, 0x8005);
	}
	if (ret > 0) {
		memcpy(m->foe_reply, out, (size_t)ret);
		m->foe_reply_length = (size_t)ret;
	}
	return ret;
}

static int eoe(struct ecat_mailbox *m, const uint8_t *in, size_t n)
{
	if (n < 4) {
		return -EMSGSIZE;
	}
	uint16_t info = u16(in), frag = u16(in + 2);
	unsigned int number = frag & 63U;
	unsigned int frame = frag >> 12;
	size_t offset = ((frag >> 6) & 63U) * 32U;
	size_t count = n - 4;
	bool last = (info & 0x100U) != 0U;

	/* 仅支持 Ethernet fragment 类型；IP 设置等控制消息报告不支持。 */
	if ((info & 15U) != 0U || (info & 0xfc00U) != 0U) {
		m->eoe_receiving = false;
		return -ENOTSUP;
	}
	if ((info & 0x200U) != 0U) {
		if (!last || count < 4) {
			return -EPROTO;
		}
		count -= 4; /* 时间戳不属于以太网帧。 */
	}
	if (number == 0) {
		m->eoe_rx_length = 0;
		m->eoe_rx_capacity = offset;
		m->eoe_rx_fragment = 0;
		m->eoe_rx_frame = (uint8_t)frame;
		m->eoe_rx_port = (uint8_t)((info >> 4) & 15U);
		m->eoe_receiving = offset != 0 && offset <= ECAT_EOE_MAX_FRAME;
		offset = 0;
	}
	if (!m->eoe_receiving || frame != m->eoe_rx_frame ||
	    ((info >> 4) & 15U) != m->eoe_rx_port ||
	    number != m->eoe_rx_fragment || offset != m->eoe_rx_length ||
	    count > m->eoe_rx_capacity - m->eoe_rx_length ||
	    (!last && (count == 0 || count % 32 != 0))) {
		m->eoe_receiving = false;
		return -EPROTO;
	}
	memcpy(m->eoe_rx + offset, in + 4, count);
	m->eoe_rx_length += count;
	m->eoe_rx_fragment++;
	m->eoe_activity_ms = m->now_ms;
	if (!last) {
		return 0;
	}
	m->eoe_receiving = false;
	if (m->eoe_rx_length < 14) {
		return -EMSGSIZE;
	}
	if (m->ops.ethernet_receive == NULL) {
		return -ENOTSUP;
	}
	int ret = m->ops.ethernet_receive(m->ops.context, m->eoe_rx,
					m->eoe_rx_length);
	if (ret < 0) {
		/* 网络层背压是丢帧，不应伪装成邮箱协议长度错误。 */
		if (m->drive->eoe_dropped != UINT32_MAX) {
			m->drive->eoe_dropped++;
		}
		return 0;
	}

	return ret < 0 ? ret : 0;
}

int ecat_mailbox_handle(struct ecat_mailbox *m, const uint8_t *in,
			size_t n, uint8_t *out, size_t cap, uint64_t now_ms)
{
	if (m == NULL || m->drive == NULL || in == NULL || out == NULL ||
	    n < 6 || n > ECAT_MBX_MAX || cap < ECAT_MBX_MAX) {
		return -EINVAL;
	}
	size_t length = u16(in);
	uint8_t type = in[5] & 15U;
	int ret;

	if (length > n - 6) {
		return -EMSGSIZE;
	}
	n = length + 6;
	m->now_ms = now_ms;
	if (m->sdo_active && now_ms - m->sdo_activity_ms > ECAT_MBX_TIMEOUT_MS) {
		m->sdo_active = false;
		m->sdo_expired = true;
		m->previous_request_length = 0;
	}
	/* 同一个非零邮箱计数器且内容一致时重放响应，禁止重复执行写操作。 */
	if ((in[5] & 0x70U) != 0U && n == m->previous_request_length &&
	    memcmp(in, m->previous_request, n) == 0) {
		memcpy(out, m->previous_response, m->previous_response_length);
		return (int)m->previous_response_length;
	}
	memset(out, 0, cap);
	if (m->boot_mode && type != 4) {
		ret = -ENOTSUP;
	} else if (type == 3) {
		ret = coe(m, in + 6, length, out + 6);
	} else if (type == 4) {
		ret = foe(m, in + 6, length, out + 6);
	} else if (type == 2) {
		ret = eoe(m, in + 6, length);
		if (ret == 0) {
			goto remember;
		}
	} else {
		ret = -ENOTSUP;
	}
	if (ret < 0) {
		/* Mailbox Error: 类型 1 表示邮箱层错误，detail 2/6 表示协议/长度。 */
		type = 0;
		put16(out + 6, 1);
		put16(out + 8, ret == -ENOTSUP ? 2 : 6);
		ret = 4;
	}
	if (ret > 0) {
		put16(out, (uint16_t)ret);
		m->tx_counter = m->tx_counter % 7U + 1U;
		out[5] = (uint8_t)((m->tx_counter << 4) | type);
		ret += 6;
	}
remember:
	memcpy(m->previous_request, in, n);
	m->previous_request_length = n;
	memcpy(m->previous_response, out, (size_t)ret);
	m->previous_response_length = (size_t)ret;
	return ret;
}

int ecat_mailbox_queue_ethernet(struct ecat_mailbox *m,
			       const uint8_t *frame, size_t length)
{
	if (m == NULL || frame == NULL || length < 14 ||
	    length > ECAT_EOE_MAX_FRAME) {
		return -EINVAL;
	}
	if (m->eoe_tx_length != 0) {
		return -EBUSY;
	}
	memcpy(m->eoe_tx, frame, length);
	m->eoe_tx_length = length;
	m->eoe_tx_offset = 0;
	m->eoe_tx_fragment = 0;
	m->eoe_tx_frame = (m->eoe_tx_frame + 1U) & 15U;
	return 0;
}

static void eoe_transmit(struct ecat_mailbox *m)
{
	size_t count = m->tx_size - 10U;
	size_t remaining = m->eoe_tx_length - m->eoe_tx_offset;
	bool last = remaining <= count;

	if (last) {
		count = remaining;
	} else {
		count &= ~(size_t)31;
	}
	uint16_t blocks = (uint16_t)(m->eoe_tx_fragment == 0 ?
		(m->eoe_tx_length + 31U) / 32U : m->eoe_tx_offset / 32U);
	uint8_t *out = m->response;

	memset(out, 0, m->tx_size);
	put16(out, (uint16_t)(count + 4));
	m->tx_counter = m->tx_counter % 7U + 1U;
	out[5] = (uint8_t)(2U | (m->tx_counter << 4));
	put16(out + 6, last ? 0x100 : 0);
	put16(out + 8, (uint16_t)(m->eoe_tx_fragment | (blocks << 6) |
				   (m->eoe_tx_frame << 12)));
	memcpy(out + 10, m->eoe_tx + m->eoe_tx_offset, count);
	m->pending = count + 10;
	m->eoe_tx_offset += count;
	m->eoe_tx_fragment++;
	if (last) {
		m->eoe_tx_length = 0;
	}
}

int ecat_mailbox_poll(struct ecat_mailbox *m, const struct ecat_esc *esc,
		      uint64_t now_ms)
{
	uint8_t sm[16];
	int ret = ecat_esc_read(esc, 0x0800, sm, sizeof(sm));

	if (ret != 0) {
		return ret;
	}
	if (m->sdo_active && now_ms - m->sdo_activity_ms > ECAT_MBX_TIMEOUT_MS) {
		m->sdo_active = false;
		m->sdo_expired = true;
		m->previous_request_length = 0;
	}
	/* 重传恢复过程中若上次重新启用 SM1 失败，本次先重试。 */
	if (m->repeat_disabled) {
		uint8_t control = sm[15] & (uint8_t)~1U;

		ret = ecat_esc_write(esc, 0x080f, &control, 1);
		if (ret != 0) {
			return ret;
		}
		m->repeat_disabled = false;
		sm[15] = control;
		sm[13] &= (uint8_t)~8U;
	}
	if (m->foe_open && now_ms - m->foe_activity_ms > ECAT_MBX_TIMEOUT_MS) {
		foe_close(m, false);
		m->previous_request_length = 0;
		m->foe_request_length = 0;
	}
	if (m->eoe_receiving && now_ms - m->eoe_activity_ms > ECAT_MBX_TIMEOUT_MS) {
		m->eoe_receiving = false;
		m->previous_request_length = 0;
	}
	uint16_t rx = u16(sm), tx = u16(sm + 8);
	uint16_t rn = u16(sm + 2), tn = u16(sm + 10);

	/* SM0 为主站写入邮箱，SM1 为主站读取邮箱；不覆盖主站配置。 */
	if ((sm[6] & 1U) == 0 || (sm[14] & 1U) == 0 ||
	    (sm[7] & 1U) != 0 || (sm[15] & 1U) != 0) {
		return -EAGAIN;
	}
	if ((sm[4] & 15U) != 6U || (sm[12] & 15U) != 2U ||
	    rn < 42 || tn < 42 || rn > ECAT_MBX_MAX || tn > ECAT_MBX_MAX ||
	    rx < 0x1000 || tx < 0x1000 || rx + rn > 0x2000 || tx + tn > 0x2000 ||
	    (rx < tx + tn && tx < rx + rn)) {
		return -EINVAL;
	}
	if (m->rx_address != rx || m->tx_address != tx ||
	    m->rx_size != rn || m->tx_size != tn) {
		ecat_mailbox_reset(m);
		m->rx_address = rx;
		m->tx_address = tx;
		m->rx_size = rn;
		m->tx_size = tn;
	}
	bool full = (sm[13] & 8U) != 0;
	bool repeat = ((sm[14] ^ sm[15]) & 2U) != 0;

	if (!m->repeat_active && !m->repeat_preparing && m->sent_valid && !full) {
		/* 记录最后已被主站读取的 A，而不是尚未读取的下一帧 B。 */
		memcpy(m->last_read, m->sent, tn);
		m->last_read_valid = true;
		m->sent_valid = false;
		m->last_read_file_commit = m->sent_file_commit;
		m->sent_file_commit = false;
		if (!repeat && m->last_read_file_commit && m->ops.file_acknowledged != NULL) {
			m->last_read_file_commit = false;
			m->ops.file_acknowledged(m->ops.context);
		}
	}
	if (repeat) {
		if (!m->last_read_valid) {
			return -EPROTO;
		}
		if (!m->repeat_active) {
			m->repeat_preparing = true;
			if (full) {
				/* B 已在邮箱时先保存 B，复位 SM1 后才能重写 A。 */
				uint8_t control = sm[15] | 1U;

				ret = ecat_esc_write(esc, 0x080f, &control, 1);
				if (ret != 0) {
					return ret;
				}
				m->repeat_disabled = true;
				control &= (uint8_t)~1U;
				ret = ecat_esc_write(esc, 0x080f, &control, 1);
				if (ret != 0) {
					return ret;
				}
				m->repeat_disabled = false;
			}
			ret = ecat_esc_write(esc, tx, m->last_read, tn);
			if (ret != 0) {
				return ret;
			}
			m->repeat_active = true;
			m->repeat_preparing = false;
		}
		/* 只有 A 成功写回后才确认 Repeat Request。 */
		uint8_t control = (sm[15] & (uint8_t)~2U) | (sm[14] & 2U);

		return ecat_esc_write(esc, 0x080f, &control, 1);
	}
	if (m->repeat_active) {
		if (full) {
			return 0;
		}
		if (m->last_read_file_commit && m->ops.file_acknowledged != NULL) {
			m->last_read_file_commit = false;
			m->ops.file_acknowledged(m->ops.context);
		}
		if (m->sent_valid) {
			/* 重传的 A 已读走，恢复之前被挤出的 B。 */
			ret = ecat_esc_write(esc, tx, m->sent, tn);
			if (ret == 0) {
				m->repeat_active = false;
			}
			return ret;
		}
		m->repeat_active = false;
	}
	if (m->pending == 0 && m->foe_deferred) {
		memset(m->response, 0, sizeof(m->response));
		int count = foe_write_pending(m, m->response + 6);

		if (count > 0) {
			put16(m->response, (uint16_t)count);
			m->tx_counter = m->tx_counter % 7U + 1U;
			m->response[5] = (uint8_t)((m->tx_counter << 4) | 4U);
			m->pending = (size_t)count + 6;
			/* 延迟响应替换此前缓存的空响应，使邮箱重传得到最终 ACK。 */
			memcpy(m->previous_response, m->response, m->pending);
			m->previous_response_length = m->pending;
		}
	}
	if (m->pending == 0 && !m->foe_deferred && !m->info_pending && (sm[5] & 8U) != 0U) {
		ret = ecat_esc_read(esc, rx, m->request, rn);
		if (ret != 0) {
			return ret;
		}
		ret = ecat_mailbox_handle(m, m->request, rn, m->response,
					 sizeof(m->response), now_ms);
		if (ret < 0) {
			return ret;
		}
		m->pending = (size_t)ret;
	}
	if (m->pending == 0 && m->info_pending && !m->boot_mode) {
		memset(m->response, 0, sizeof(m->response));
		int count = info_fragment(m, m->response + 6);

		put16(m->response, (uint16_t)count);
		m->tx_counter = m->tx_counter % 7U + 1U;
		m->response[5] = (uint8_t)((m->tx_counter << 4) | 3U);
		m->pending = (size_t)count + 6;
	}
	if (m->pending == 0 && m->drive->emergency_count != 0 && !m->boot_mode) {
		struct ecat_drive *d = m->drive;
		struct ecat_emergency emergency = d->emergencies[d->emergency_head];

		memset(m->response, 0, sizeof(m->response));
		put16(m->response, 10);
		put16(m->response + 6, 0x1000);
		put16(m->response + 8, emergency.code);
		m->response[10] = emergency.error_register;
		m->tx_counter = m->tx_counter % 7U + 1U;
		m->response[5] = (uint8_t)((m->tx_counter << 4) | 3U);
		m->pending = 16;
		d->emergency_head = (d->emergency_head + 1U) % 4U;
		d->emergency_count--;
	}
	if (m->pending == 0 && m->eoe_tx_length != 0 && !m->boot_mode) {
		eoe_transmit(m);
	}
	if (m->pending != 0 && (sm[13] & 8U) == 0U) {
		if (m->pending > tn) {
			return -EMSGSIZE;
		}
		/* 必须触及 SM 最后一个字节，才能提交邮箱。 */
		memset(m->response + m->pending, 0, tn - m->pending);
		ret = ecat_esc_write(esc, tx, m->response, tn);
		if (ret == 0) {
			memcpy(m->sent, m->response, tn);
			m->sent_valid = true;
			m->sent_file_commit = m->foe_commit_pending;
			m->foe_commit_pending = false;
			m->pending = 0;
		}
		return ret;
	}
	return 0;
}

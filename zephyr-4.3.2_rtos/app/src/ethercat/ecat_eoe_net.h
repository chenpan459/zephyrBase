/* SPDX-License-Identifier: Apache-2.0 */
#ifndef APP_ECAT_EOE_NET_H_
#define APP_ECAT_EOE_NET_H_
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
int ecat_eoe_net_configure(const uint8_t mac[6]);
int ecat_eoe_net_receive(void *context, const uint8_t *frame, size_t length);
void ecat_eoe_net_set_link(bool online);
#endif

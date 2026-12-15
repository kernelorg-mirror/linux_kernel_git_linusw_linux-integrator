/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _RTL8366RB_QOS_H
#define _RTL8366RB_QOS_H

#include "realtek.h"

#define RTL8366RB_QOS_PORT_PRIO_REG(port)	(0x020c + (port) / 5)
#define RTL8366RB_QOS_PORT_PRIO_SHIFT(port)	(3 * ((port) % 5))

int rtl8366rb_qos_set_port_prio(struct realtek_priv *priv, int port, u8 iprio,
				u8 untag_pcp);

int rtl8366rb_qos_init(struct realtek_priv *priv);
int rtl8366rb_qos_get_port_prio(struct realtek_priv *priv, int port);
int rtl8366rb_qos_set_pcp_prio(struct realtek_priv *priv, u8 pcp, u8 iprio);
int rtl8366rb_qos_get_dscp_prio(struct realtek_priv *priv, u8 dscp);
int rtl8366rb_qos_set_dscp_prio(struct realtek_priv *priv, u8 dscp, u8 iprio);
int rtl8366rb_qos_set_apptrust(struct realtek_priv *priv, int port,
			       const bool *trust, unsigned int n);
int rtl8366rb_qos_get_apptrust(struct realtek_priv *priv, int port, bool *trust,
			       unsigned int n);

#endif

// SPDX-License-Identifier: GPL-2.0-only
/* RTL8366RB QoS register access.
 *
 * Register layout from rtl8366rb_api.c and rtl8368s_asicdrv.c in the vendor
 * source. This is not the RTL8366S register layout. The shared rtl83xx QoS
 * helpers use 802.1Q traffic types. Translate these to PCP values for hardware:
 * with QoS enabled, newly inserted VLAN tags carry the classified priority.
 */

#include <linux/bitfield.h>
#include <linux/regmap.h>
#include <net/ieee8021q.h>

#include "realtek.h"
#include "rtl83xx.h"
#include "rtl83xx-qos.h"
#include "rtl8366rb.h"
#include "rtl8366rb-qos.h"

#define RTL8366RB_QOS_DSCP_BASE			0x020e
#define RTL8366RB_QOS_PCP_REG(pcp)		(0x021a + (pcp) / 4)
#define RTL8366RB_QOS_PRIDEC_REG			0x021c
#define RTL8366RB_QOS_PRIDEC_DSCP_MASK		GENMASK(7, 4)
#define RTL8366RB_QOS_PRIDEC_PCP_MASK		GENMASK(11, 8)
#define RTL8366RB_QOS_PRIDEC_PORT_MASK		GENMASK(15, 12)
#define RTL8366RB_QOS_QNUM_REG(port)		(0x021d + (port) / 5)
#define RTL8366RB_QOS_QMAP_BASE			0x0220
#define RTL8366RB_QOS_REMARK_REG			0x022a
#define RTL8366RB_QOS_REMARK_MASK			GENMASK(1, 0)
#define RTL8366RB_QOS_NUM_QUEUES			4
#define RTL8366RB_QOS_INGRESS_BW_REG(port)		(0x0200 + (port))
#define RTL8366RB_QOS_EGRESS_BW_REG(port)		(0x02d1 + (port))
#define RTL8366RB_QOS_BW_MASK			GENMASK(13, 0)
#define RTL8366RB_QOS_WFQ_REG(port)		(0x02d9 + (port) / 2)
#define RTL8366RB_QOS_SCHED_REG(port)		(0x02f7 + (port) / 5)
#define RTL8366RB_QOS_SCHED_DISABLE		GENMASK(2, 0)
#define RTL8366RB_QOS_SCHED_RATE_DISABLE		GENMASK(1, 0)
#define RTL8366RB_QOS_QDESC_REG(port, group)	(0x0231 + 3 * (port) + (group))
#define RTL8366RB_QOS_QPKT_REG(port, group)	(0x0249 + 3 * (port) + (group))
#define RTL8366RB_QOS_PORT_FCOFF_REG(port)		(0x0261 + 2 * (port))
#define RTL8366RB_QOS_PORT_FCON_REG(port)		(0x0262 + 2 * (port))
#define RTL8366RB_QOS_BUFFER_DROP_REG		0x0080
#define RTL8366RB_QOS_SHARED_FCOFF_REG		0x0081
#define RTL8366RB_QOS_SHARED_FCON_REG		0x0082
#define RTL8366RB_QOS_SYSTEM_FCOFF_REG		0x0083
#define RTL8366RB_QOS_SYSTEM_FCON_REG		0x0084
#define RTL8366RB_QOS_PACKET_PAGES_REG		0x0087
#define RTL8366RB_QOS_QUEUE_GAP_REG		0x02f5
#define RTL8366RB_QOS_RESET_REG			0x0100
#define RTL8366RB_QOS_RESET_QUEUES		BIT(2)

/**
 * rtl8366rb_qos_get_port_prio() - read a port's internal default priority
 * @priv: Realtek switch instance
 * @port: Physical ingress port number, from 0 to 5
 *
 * Context: Process context. May sleep.
 * Return: Internal priority as an IEEE 802.1Q traffic type, or a negative
 * error number.
 */
int rtl8366rb_qos_get_port_prio(struct realtek_priv *priv, int port)
{
	u32 val;
	int ret;

	ret = regmap_read(priv->map, RTL8366RB_QOS_PORT_PRIO_REG(port), &val);
	if (ret)
		return ret;

	return ieee8021q_pcp_to_tt((val >> RTL8366RB_QOS_PORT_PRIO_SHIFT(port)) & 7);
}

/**
 * rtl8366rb_qos_set_pcp_prio() - set a global PCP-to-priority mapping
 * @priv: Realtek switch instance
 * @pcp: Ingress IEEE 802.1p priority, from 0 to 7
 * @iprio: Internal priority as an IEEE 802.1Q traffic type, from 0 to 7
 *
 * The mapping applies to every port that trusts PCP classification.
 *
 * Context: Process context. May sleep.
 * Return: Zero on success or a negative error number.
 */
int rtl8366rb_qos_set_pcp_prio(struct realtek_priv *priv, u8 pcp, u8 iprio)
{
	unsigned int shift = 3 * (pcp % 4);
	int prio = ieee8021q_tt_to_pcp(iprio);

	if (prio < 0)
		return prio;

	return regmap_update_bits(priv->map, RTL8366RB_QOS_PCP_REG(pcp),
				 7 << shift, prio << shift);
}

/**
 * rtl8366rb_qos_get_dscp_prio() - read a global DSCP-to-priority mapping
 * @priv: Realtek switch instance
 * @dscp: Differentiated Services Code Point, from 0 to 63
 *
 * Serialize reads of entries spanning two registers with other map users.
 *
 * Context: Process context. Takes priv->map_lock.
 * Return: Internal priority as an IEEE 802.1Q traffic type, or a negative
 * error number.
 */
int rtl8366rb_qos_get_dscp_prio(struct realtek_priv *priv, u8 dscp)
{
	unsigned int reg = RTL8366RB_QOS_DSCP_BASE + (3 * dscp) / 16;
	unsigned int shift = (3 * dscp) % 16;
	u32 lo, hi;
	int ret;

	/* Unlike PCP, DSCP fields are packed without padding. Eight of the
	 * 64 entries straddle a register boundary. Serialize both accesses.
	 */
	rtl83xx_lock(priv);
	ret = regmap_read(priv->map_nolock, reg, &lo);
	if (ret)
		goto out;
	if (shift > 13) {
		ret = regmap_read(priv->map_nolock, reg + 1, &hi);
		if (ret)
			goto out;
		lo |= hi << 16;
	}
	ret = ieee8021q_pcp_to_tt((lo >> shift) & 7);
out:
	rtl83xx_unlock(priv);
	return ret;
}

/**
 * rtl8366rb_qos_set_dscp_prio() - set a global DSCP-to-priority mapping
 * @priv: Realtek switch instance
 * @dscp: Differentiated Services Code Point, from 0 to 63
 * @iprio: Internal priority as an IEEE 802.1Q traffic type, from 0 to 7
 *
 * Serialize updates of entries spanning two registers. If the second write
 * fails, attempt to restore the first register. The lock does not make the
 * two writes atomic to packet classification in hardware.
 *
 * Context: Process context. Takes priv->map_lock.
 * Return: Zero on success or a negative error number.
 */
int rtl8366rb_qos_set_dscp_prio(struct realtek_priv *priv, u8 dscp, u8 iprio)
{
	unsigned int reg = RTL8366RB_QOS_DSCP_BASE + (3 * dscp) / 16;
	unsigned int shift = (3 * dscp) % 16;
	u32 mask = 7 << shift, val;
	u32 old;
	int ret;

	ret = ieee8021q_tt_to_pcp(iprio);
	if (ret < 0)
		return ret;
	val = ret << shift;

	rtl83xx_lock(priv);
	ret = regmap_read(priv->map_nolock, reg, &old);
	if (ret)
		goto out;
	ret = regmap_update_bits(priv->map_nolock, reg, mask & 0xffff,
				 val & 0xffff);
	if (ret || shift <= 13)
		goto out;
	ret = regmap_update_bits(priv->map_nolock, reg + 1, mask >> 16,
				 val >> 16);
	if (ret && regmap_write(priv->map_nolock, reg, old))
		dev_err(priv->dev, "failed to restore DSCP priority\n");
out:
	rtl83xx_unlock(priv);
	return ret;
}

/**
 * rtl8366rb_qos_set_apptrust() - set switch-wide classification trust
 * @priv: Realtek switch instance
 * @port: Requested port; the setting affects all ports, including the CPU
 * @trust: Enabled sources indexed by enum rtl83xx_apptrust_slot
 * @n: Number of elements in @trust; must equal RTL83XX_APPTRUST_COUNT
 *
 * Apply fixed precedence DSCP, then PCP, then the port default. Disable
 * untrusted sources and ACL priority selection in the same register write.
 *
 * Context: Process context. May sleep.
 * Return: Zero on success or a negative error number.
 */
int rtl8366rb_qos_set_apptrust(struct realtek_priv *priv, int port,
			       const bool *trust, unsigned int n)
{
	u32 val = FIELD_PREP(RTL8366RB_QOS_PRIDEC_PORT_MASK, 1);

	if (n != RTL83XX_APPTRUST_COUNT)
		return -EINVAL;

	/* One global decision register, including the CPU port. Ranks are
	 * one-hot: DSCP (4) > PCP (2) > port (1). Zero disables a source.
	 * ACL remains disabled. Write all sources together.
	 */
	if (trust[RTL83XX_APPTRUST_DSCP])
		val |= FIELD_PREP(RTL8366RB_QOS_PRIDEC_DSCP_MASK, 4);
	if (trust[RTL83XX_APPTRUST_PCP])
		val |= FIELD_PREP(RTL8366RB_QOS_PRIDEC_PCP_MASK, 2);

	return regmap_write(priv->map, RTL8366RB_QOS_PRIDEC_REG, val);
}

/**
 * rtl8366rb_qos_get_apptrust() - read switch-wide classification trust
 * @priv: Realtek switch instance
 * @port: Requested port; the hardware setting is shared by all ports
 * @trust: Output array indexed by enum rtl83xx_apptrust_slot
 * @n: Number of elements in @trust; must equal RTL83XX_APPTRUST_COUNT
 *
 * Context: Process context. May sleep.
 * Return: Zero on success or a negative error number.
 */
int rtl8366rb_qos_get_apptrust(struct realtek_priv *priv, int port, bool *trust,
			       unsigned int n)
{
	u32 val;
	int ret;

	if (n != RTL83XX_APPTRUST_COUNT)
		return -EINVAL;
	ret = regmap_read(priv->map, RTL8366RB_QOS_PRIDEC_REG, &val);
	if (ret)
		return ret;

	trust[RTL83XX_APPTRUST_DSCP] = !!(val & RTL8366RB_QOS_PRIDEC_DSCP_MASK);
	trust[RTL83XX_APPTRUST_PCP] = !!(val & RTL8366RB_QOS_PRIDEC_PCP_MASK);
	return 0;
}

/**
 * rtl8366rb_qos_init_port() - initialize a port's QoS baseline
 * @priv: Realtek switch instance
 * @port: Available physical port number, from 0 to 5
 *
 * Select four strict-priority queues, disable rate limiting, program buffer
 * thresholds and initialize the default internal priority and untagged PCP.
 *
 * Context: Process context during switch setup. May sleep.
 * Return: Zero on success or a negative error number.
 */
static int rtl8366rb_qos_init_port(struct realtek_priv *priv, int port)
{
	unsigned int shift = 3 * (port % 5);
	int group, ret;

	/* The queue count is literal, not the table index. Four selects the
	 * table at (4 - 1) * 8 and uses hardware QIDs 0, 1, 2 and 5.
	 */
	ret = regmap_update_bits(priv->map, RTL8366RB_QOS_QNUM_REG(port),
				 7 << shift, RTL8366RB_QOS_NUM_QUEUES << shift);
	if (ret)
		return ret;
	/* Keep the port scheduler enabled even when all queues are strict.
	 * Disable only average/peak rate limiting; select queue types below.
	 */
	ret = regmap_update_bits(priv->map, RTL8366RB_QOS_SCHED_REG(port),
				 RTL8366RB_QOS_SCHED_DISABLE << shift,
				 RTL8366RB_QOS_SCHED_RATE_DISABLE << shift);
	if (ret)
		return ret;
	ret = regmap_update_bits(priv->map, RTL8366RB_QOS_WFQ_REG(port),
				 0x3f << (6 * (port % 2)), 0);
	if (ret)
		return ret;
	ret = regmap_update_bits(priv->map, RTL8366RB_QOS_INGRESS_BW_REG(port),
				 RTL8366RB_QOS_BW_MASK, RTL8366RB_QOS_BW_MASK);
	if (ret)
		return ret;
	ret = regmap_update_bits(priv->map, RTL8366RB_QOS_EGRESS_BW_REG(port),
				 RTL8366RB_QOS_BW_MASK, RTL8366RB_QOS_BW_MASK);
	if (ret)
		return ret;

	/* Vendor four-queue buffer thresholds. Descriptor units are two
	 * descriptors; packet units are four packets. Groups are Q0, Q1..4,
	 * and Q5. This is ordinary buffer flow control, not PFC.
	 */
	for (group = 0; group < 3; group++) {
		ret = regmap_write(priv->map, RTL8366RB_QOS_QDESC_REG(port, group),
				   (32 << 9) | 36);
		if (ret)
			return ret;
		ret = regmap_update_bits(priv->map,
					 RTL8366RB_QOS_QPKT_REG(port, group),
					 GENMASK(9, 0), (5 << 6) | 6);
		if (ret)
			return ret;
	}
	ret = regmap_write(priv->map, RTL8366RB_QOS_PORT_FCOFF_REG(port),
			   (276 << 6) | 0x3f);
	if (ret)
		return ret;
	ret = regmap_update_bits(priv->map, RTL8366RB_QOS_PORT_FCON_REG(port),
				 GENMASK(9, 0), 288);
	if (ret)
		return ret;
	return rtl83xx_qos_init_port(&priv->ds, port);
}

/**
 * rtl8366rb_qos_init() - initialize QoS classification and scheduling
 * @priv: Realtek switch instance
 *
 * Initialize the global PCP and DSCP mappings and four-queue traffic-type
 * mapping. Configure available ports, disable remarking, enable QoS and
 * reset the queues. Initially only the port default priority is trusted.
 * On success, advertise four transmit queues and global DSCP mappings to DSA.
 *
 * Context: Process context during switch setup, while ports are blocked.
 * Return: Zero on success or a negative error number.
 */
int rtl8366rb_qos_init(struct realtek_priv *priv)
{
	/* The vendor four-queue layout uses Q0, Q1, Q2 and Q5. On DIR-685
	 * (revision 3), requesting six queues still selects this table;
	 * directing traffic to the inactive Q3/Q4 can stall forwarding.
	 */
	static const u8 queue_ids[RTL8366RB_QOS_NUM_QUEUES] = { 0, 1, 2, 5 };
	static const struct {
		u16 reg;
		u16 mask;
		u16 val;
	} thresholds[] = {
		{ RTL8366RB_QOS_BUFFER_DROP_REG, GENMASK(9, 0), 1000 },
		{ RTL8366RB_QOS_SHARED_FCOFF_REG, GENMASK(9, 0), 360 },
		{ RTL8366RB_QOS_SHARED_FCON_REG, GENMASK(9, 0), 384 },
		{ RTL8366RB_QOS_SYSTEM_FCOFF_REG, GENMASK(9, 0), 526 },
		{ RTL8366RB_QOS_SYSTEM_FCON_REG, GENMASK(9, 0), 562 },
		{ RTL8366RB_QOS_PACKET_PAGES_REG, BIT(15) | GENMASK(8, 0), 0x60 },
		{ RTL8366RB_QOS_QUEUE_GAP_REG, GENMASK(8, 0), 72 },
	};
	bool trust[RTL83XX_APPTRUST_COUNT] = { };
	struct dsa_switch *ds = &priv->ds;
	struct dsa_port *dp;
	int i, ret;
	u32 val;

	ret = regmap_update_bits(priv->map, RTL8366RB_SGCR,
				 RTL8366RB_SGCR_QOS_EN, 0);
	if (ret)
		return ret;
	ret = rtl8366rb_qos_set_apptrust(priv, 0, trust, ARRAY_SIZE(trust));
	if (ret)
		return ret;
	ret = rtl83xx_qos_init(ds);
	if (ret)
		return ret;
	for (i = 0; i < IEEE8021Q_TT_MAX; i++) {
		unsigned int entry = (RTL8366RB_QOS_NUM_QUEUES - 1) * 8 + i;
		unsigned int shift = 3 * (entry % 5);
		int tt = ieee8021q_pcp_to_tt(i);
		int tc = ieee8021q_tt_to_tc(tt, RTL8366RB_QOS_NUM_QUEUES);

		/* Hardware priorities use PCP encoding, where 1 is below 0. */
		if (tc < 0)
			return tc;
		ret = regmap_update_bits(priv->map,
					 RTL8366RB_QOS_QMAP_BASE + entry / 5,
					 7 << shift, queue_ids[tc] << shift);
		if (ret)
			return ret;
	}
	for (i = 0; i < ARRAY_SIZE(thresholds); i++) {
		ret = regmap_update_bits(priv->map, thresholds[i].reg,
					 thresholds[i].mask, thresholds[i].val);
		if (ret)
			return ret;
	}
	dsa_switch_for_each_available_port(dp, ds) {
		ret = rtl8366rb_qos_init_port(priv, dp->index);
		if (ret)
			return ret;
	}
	/* Classify without rewriting the packet's PCP or DSCP. */
	ret = regmap_update_bits(priv->map, RTL8366RB_QOS_REMARK_REG,
				 RTL8366RB_QOS_REMARK_MASK, 0);
	if (ret)
		return ret;
	ret = regmap_update_bits(priv->map, RTL8366RB_SGCR,
				 RTL8366RB_SGCR_QOS_EN, RTL8366RB_SGCR_QOS_EN);
	if (ret)
		return ret;
	ret = regmap_update_bits(priv->map, RTL8366RB_QOS_RESET_REG,
				 RTL8366RB_QOS_RESET_QUEUES, RTL8366RB_QOS_RESET_QUEUES);
	if (ret)
		return ret;
	ret = regmap_read_poll_timeout(priv->map, RTL8366RB_QOS_RESET_REG, val,
				       !(val & RTL8366RB_QOS_RESET_QUEUES),
				       1000, 100000);
	if (ret)
		return ret;

	ds->num_tx_queues = RTL8366RB_QOS_NUM_QUEUES;
	ds->dscp_prio_mapping_is_global = true;
	return 0;
}

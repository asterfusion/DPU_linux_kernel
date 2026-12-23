// SPDX-License-Identifier: GPL-2.0
/* Copper-side link reporting for SFP+ modules with Aquantia PHYs. */

#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/mdio.h>
#include <linux/of.h>
#include <linux/pci.h>

#include "lmac_common.h"

#define SFP_PHY_ADDR			0x56
#define MDIO_AN_TX_VEND_STATUS1		0xc800
#define SFP_MAX_DETECT_RETRIES		5
#define SFP_POLL_INTERVAL		(2 * HZ)

void cgx_sfp_link_down(struct cgx_link_user_info *info)
{
	info->link_up = 0;
	info->speed = 0;
	info->full_duplex = 0;
}

#if IS_REACHABLE(CONFIG_I2C) && IS_ENABLED(CONFIG_OF)
static struct device_node *cgx_sfp_bus_node(struct lmac *lmac)
{
	struct device_node *map, *child, *bus;
	u32 reg[2];

	for_each_compatible_node(map, NULL, "marvell,cn10k-cgx-sfp-map") {
		for_each_available_child_of_node(map, child) {
			if (of_property_read_u32_array(child, "reg", reg, 2) ||
			    reg[0] != lmac->cgx->cgx_id || reg[1] != lmac->lmac_id)
				continue;

			bus = of_parse_phandle(child, "sfp-i2c-bus", 0);
			if (bus) {
				of_node_put(child);
				of_node_put(map);
				return bus;
			}
		}
	}
	return NULL;
}

/* The module MCU needs a STOP and time to fetch the Clause 45 value.
 * Only sfp_lock spans the delay, so other mux channels remain usable.
 */
static int cgx_sfp_read(struct lmac *lmac, u8 mmd, u16 reg)
{
	u8 cmd[] = { 0x20 | (mmd & 0x1f), reg >> 8, reg & 0xff };
	struct i2c_msg msg = {
		.addr = SFP_PHY_ADDR, .len = sizeof(cmd), .buf = cmd,
	};
	u8 data[2];
	int ret;

	ret = i2c_transfer(lmac->sfp_i2c, &msg, 1);
	if (ret != 1)
		return ret < 0 ? ret : -EIO;

	msleep(20);
	msg.flags = I2C_M_RD;
	msg.len = sizeof(data);
	msg.buf = data;
	ret = i2c_transfer(lmac->sfp_i2c, &msg, 1);
	if (ret != 1)
		return ret < 0 ? ret : -EIO;

	return (data[0] << 8) | data[1];
}

static enum cgx_sfp_phy_type cgx_sfp_detect(struct lmac *lmac)
{
	u8 eeprom[37], offset = 0;
	struct i2c_msg msgs[] = {
		{ .addr = 0x50, .len = 1, .buf = &offset },
		{ .addr = 0x50, .flags = I2C_M_RD, .len = sizeof(eeprom),
		  .buf = eeprom },
	};
	int id1, id2;

	if (!lmac->sfp_i2c)
		lmac->sfp_i2c = of_get_i2c_adapter_by_node(lmac->sfp_i2c_np);
	if (!lmac->sfp_i2c ||
	    i2c_transfer(lmac->sfp_i2c, msgs, ARRAY_SIZE(msgs)) != ARRAY_SIZE(msgs))
		return CGX_SFP_PHY_UNKNOWN;

	/* A Clause 22 bridge can interpret the C45 address phase as a write. */
	if (eeprom[0] != 0x03 || eeprom[12] < 100 || (eeprom[6] & BIT(3)))
		return CGX_SFP_PHY_NONE;

	/* TSSPXT300H1 leaves both connector and compliance codes blank. */
	if (eeprom[2] != 0x22 && eeprom[36] != 0x16 && eeprom[36] != 0x1c &&
	    memchr_inv(eeprom + 3, 0, 8))
		return CGX_SFP_PHY_NONE;

	id1 = cgx_sfp_read(lmac, MDIO_MMD_PMAPMD, MDIO_DEVID1);
	if (id1 != 0x31c3 && id1 != 0x03a1)
		return CGX_SFP_PHY_NONE;

	id2 = cgx_sfp_read(lmac, MDIO_MMD_PMAPMD, MDIO_DEVID2);
	if (id2 <= 0 || id2 == 0xffff)
		return CGX_SFP_PHY_NONE;

	return CGX_SFP_PHY_AQR;
}

static int cgx_sfp_read_link(struct lmac *lmac,
			     const struct cgx_link_user_info *prev,
			     struct cgx_link_user_info *info)
{
	static const u16 speeds[8] = { 10, 100, 1000, 10000, 2500, 5000 };
	int val, val2;
	u32 speed;
	u8 duplex;

	/* Re-read only on low to clear latched link loss. */
	val = cgx_sfp_read(lmac, MDIO_MMD_AN, MDIO_STAT1);
	if (val <= 0 || val == 0xffff)
		return -EIO;
	if (!(val & MDIO_STAT1_LSTATUS)) {
		val = cgx_sfp_read(lmac, MDIO_MMD_AN, MDIO_STAT1);
		if (val <= 0 || val == 0xffff)
			return -EIO;
		if (!(val & MDIO_STAT1_LSTATUS)) {
			cgx_sfp_link_down(info);
			return 0;
		}
	}

	val = cgx_sfp_read(lmac, MDIO_MMD_AN, MDIO_AN_TX_VEND_STATUS1);
	if (val <= 0 || val == 0xffff)
		return -EIO;

	speed = speeds[(val >> 1) & 7];
	if (!speed)
		return -EIO;
	duplex = !!(val & BIT(0));

	if (!prev->link_up || prev->speed != speed || prev->full_duplex != duplex) {
		val2 = cgx_sfp_read(lmac, MDIO_MMD_AN, MDIO_AN_TX_VEND_STATUS1);
		if (val2 != val)
			return -EIO;
	}

	info->speed = speed;
	info->full_duplex = duplex;
	return 0;
}

/* Queue reads alongside firmware events so mailbox notifications stay ordered. */
static void cgx_sfp_poll(struct work_struct *work)
{
	struct lmac *lmac = container_of(to_delayed_work(work), struct lmac,
					 sfp_poll_work);
	struct cgx_link_event event = {
		.cgx_id = lmac->cgx->cgx_id,
		.lmac_id = lmac->lmac_id,
		.sfp_poll = true,
	};
	struct cgx_event_cb *cb = &lmac->event_cb;

	spin_lock_irq(&lmac->link_lock);
	event.sfp_generation = lmac->sfp_probed_generation;
	spin_unlock_irq(&lmac->link_lock);
	spin_lock_irq(&lmac->event_cb_lock);
	if (cb->notify_link_chg && cb->notify_link_chg(&event, cb->data))
		schedule_delayed_work(&lmac->sfp_poll_work, SFP_POLL_INTERVAL);
	spin_unlock_irq(&lmac->event_cb_lock);
}

void cgx_sfp_phy_init(struct lmac *lmac)
{
	mutex_init(&lmac->sfp_lock);
	INIT_DELAYED_WORK(&lmac->sfp_poll_work, cgx_sfp_poll);
	lmac->sfp_i2c_np = cgx_sfp_bus_node(lmac);
}

void cgx_sfp_phy_exit(struct lmac *lmac)
{
	/* Removal has excluded new lookups. Drain the last reader first. */
	mutex_lock(&lmac->sfp_lock);
	cancel_delayed_work_sync(&lmac->sfp_poll_work);
	if (lmac->sfp_i2c)
		i2c_put_adapter(lmac->sfp_i2c);
	of_node_put(lmac->sfp_i2c_np);
	mutex_unlock(&lmac->sfp_lock);
}

static bool cgx_sfp_link_changed(const struct cgx_link_user_info *a,
				 const struct cgx_link_user_info *b)
{
	return a->lmac_type_id != b->lmac_type_id || a->link_up != b->link_up ||
	       a->speed != b->speed || a->full_duplex != b->full_duplex ||
	       a->an != b->an || a->fec != b->fec;
}

bool cgx_sfp_resolve_link_event(struct rvu *rvu, struct cgx_link_event *event,
				bool *clear_xoff)
{
	struct cgx *cgx = rvu_cgx_pdata(event->cgx_id, rvu);
	struct cgx_link_user_info *info = &event->link_uinfo;
	struct cgx_link_user_info fw, old, prev;
	struct lmac *lmac;
	bool notify;
	bool probe = false;
	u32 generation;

	lmac = cgx_sfp_lock_port(cgx, event->cgx_id, event->lmac_id);
	if (!lmac)
		return !event->sfp_poll;

	spin_lock_irq(&lmac->link_lock);
	if (event->snapshot) {
		*info = lmac->link_info;
		*clear_xoff = lmac->fw_link_info.link_up;
		spin_unlock_irq(&lmac->link_lock);
		notify = true;
		goto out;
	}
	fw = lmac->fw_link_info;
	prev = lmac->link_info;
	generation = lmac->sfp_generation;
	spin_unlock_irq(&lmac->link_lock);

	if (!event->sfp_poll &&
	    (!info->link_up || info->lmac_type_id != LMAC_MODE_10G_R)) {
		enum cgx_sfp_phy_type prev_type = lmac->sfp_phy_type;

		cancel_delayed_work_sync(&lmac->sfp_poll_work);
		lmac->sfp_phy_type = CGX_SFP_PHY_UNKNOWN;
		lmac->sfp_detect_retries = 0;
		if (info->lmac_type_id == LMAC_MODE_10G_R)
			cgx_sfp_link_down(info);

		spin_lock_irq(&lmac->link_lock);
		old = lmac->link_info;
		lmac->link_info = *info;
		lmac->sfp_probed_generation = event->sfp_generation;
		spin_unlock_irq(&lmac->link_lock);

		notify = prev_type != CGX_SFP_PHY_AQR || cgx_sfp_link_changed(&old, info);
		goto out;
	}

	if (event->sfp_generation != generation) {
		notify = false;
		goto out;
	}

	*info = fw;
	if (!fw.link_up || fw.lmac_type_id != LMAC_MODE_10G_R) {
		notify = false;
		goto out;
	}

	/* Only the timer consumes retries; snapshots are read-only. */
	if (generation != lmac->sfp_probed_generation) {
		lmac->sfp_detect_retries = 0;
		lmac->sfp_phy_type = CGX_SFP_PHY_UNKNOWN;
		spin_lock_irq(&lmac->link_lock);
		lmac->sfp_probed_generation = generation;
		spin_unlock_irq(&lmac->link_lock);
		probe = true;
	} else if (event->sfp_poll &&
		   lmac->sfp_phy_type == CGX_SFP_PHY_UNKNOWN) {
		lmac->sfp_detect_retries++;
		probe = true;
	}

	if (probe) {
		lmac->sfp_phy_type = cgx_sfp_detect(lmac);
		if (lmac->sfp_phy_type == CGX_SFP_PHY_UNKNOWN &&
		    lmac->sfp_detect_retries >= SFP_MAX_DETECT_RETRIES)
			lmac->sfp_phy_type = CGX_SFP_PHY_NONE;
	}

	if (lmac->sfp_phy_type == CGX_SFP_PHY_AQR &&
	    cgx_sfp_read_link(lmac, &prev, info)) {
		notify = false;
		goto rearm;
	}

	/* An IRQ may have invalidated the sample during a split read. */
	spin_lock_irq(&lmac->link_lock);
	if (generation != lmac->sfp_generation ||
	    lmac->fw_link_info.lmac_type_id != LMAC_MODE_10G_R) {
		spin_unlock_irq(&lmac->link_lock);
		notify = false;
		goto out;
	}
	old = lmac->link_info;
	info->fec = lmac->fw_link_info.fec;
	lmac->link_info = *info;
	spin_unlock_irq(&lmac->link_lock);

	if (lmac->sfp_phy_type == CGX_SFP_PHY_AQR)
		notify = cgx_sfp_link_changed(&old, info);
	else
		notify = !event->sfp_poll;

rearm:
	spin_lock_irq(&lmac->event_cb_lock);
	if (lmac->event_cb.notify_link_chg && lmac->sfp_phy_type != CGX_SFP_PHY_NONE)
		schedule_delayed_work(&lmac->sfp_poll_work, SFP_POLL_INTERVAL);
	spin_unlock_irq(&lmac->event_cb_lock);
out:
	mutex_unlock(&lmac->sfp_lock);
	return notify;
}
#else
void cgx_sfp_phy_init(struct lmac *lmac)
{
}

void cgx_sfp_phy_exit(struct lmac *lmac)
{
}

bool cgx_sfp_resolve_link_event(struct rvu *rvu, struct cgx_link_event *event,
				bool *clear_xoff)
{
	return true;
}
#endif

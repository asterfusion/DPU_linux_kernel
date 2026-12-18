// SPDX-License-Identifier: GPL-2.0
/* CN10K SyncE recovered clock selectors. */
#include <linux/arm-smccc.h>
#include <linux/io.h>
#include <linux/kobject.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/sysfs.h>

#define PHY_MDIO_SMC		0xc2000e04
#define PHY_C22_PAGE(p)		(((p) & 0x1f) << 2)
#define PHY_C45_DEV(d)		((((d) & 0x1f) << 2) | BIT(1))
#define PHY_OUI_MARVELL		0x002b

/* 88X6141, MV-S111540-00D, PDF pp. 29, 32-33. */
#define RCLK_6141_MUX		0xf426
#define RCLK_6141_MUX_COPY1	0x0044
#define RCLK_6141_CTRL		0xf422
/* F422[2:1] selects the line-side source within this PHY. */
static const struct {
	const char *name;
	u16 ctrl;
} rclk_6141_sources[] = {
	{ "line0_10g", 0x0721 },
	{ "line0_25g", 0x0921 },
	{ "line1_10g", 0x0723 },
	{ "line1_25g", 0x0923 },
};

/* 88E1781, Page 18 Reg 27 (General Control Register 2). */
#define RCLK_1781_PORTS		8
#define RCLK_1781_PAGE		18
#define RCLK_1781_REG		0x1b
#define RCLK_1781_FREQ_125M	BIT(12)
#define RCLK_1781_LINK_DOWN_DIS	BIT(11)
#define RCLK_1781_SEL2		BIT(9)
#define RCLK_1781_SEL1		BIT(8)
#define RCLK_1781_ENABLE	(RCLK_1781_FREQ_125M | RCLK_1781_LINK_DOWN_DIS | RCLK_1781_SEL1)

/* 88E2540, Dev 31 Reg 0xF002 (RCLK Clock Control, 25 MHz). */
#define RCLK_2540_PORTS		4
#define RCLK_2540_REG		0xf002
#define RCLK_2540_ENABLE	BIT(0)

/* CN103XX-HM-A-1.3P, GPIO_CLK_SYNCE(0), PDF p. 3678. */
#define GPIO_CLK_SYNCE0		0x803000000060ULL
#define GPIO_CLK_X1		0x104
#define GPIO_CLK_X2		0x004

enum rclk_phy_mode {
	RCLK_MODE_88X6141,
	RCLK_MODE_88E1781_2540,
};

static DEFINE_MUTEX(rclk_lock);
static struct kobject *synce_kobj;
static void __iomem *gpio_clk;
static enum rclk_phy_mode phy_mode = RCLK_MODE_88X6141;

static int phy_mdio(unsigned int eth, unsigned int lmac, unsigned int mode,
		    u16 reg, bool write, u16 value)
{
	struct arm_smccc_res res;

	arm_smccc_smc(PHY_MDIO_SMC, mode | write,
		      ((u32)value << 16) | reg, eth, lmac, 0, 0, 0, &res);
	return res.a0 ? -EIO : (write ? 0 : res.a1 & 0xffff);
}

static int phy_6141_rclk(unsigned int lmac, u16 requested, char *buf)
{
	unsigned int mode = PHY_C45_DEV(31);
	int mux, ctrl, ret;
	unsigned int i;

	if (requested) {
		ret = phy_mdio(2, lmac, mode, RCLK_6141_MUX, true, RCLK_6141_MUX_COPY1);
		if (ret)
			return ret;
		ret = phy_mdio(2, lmac, mode, RCLK_6141_CTRL, true, requested);
		if (ret)
			return ret;
	}
	mux = phy_mdio(2, lmac, mode, RCLK_6141_MUX, false, 0);
	if (mux < 0)
		return mux;
	ctrl = phy_mdio(2, lmac, mode, RCLK_6141_CTRL, false, 0);
	if (ctrl < 0)
		return ctrl;
	if (requested)
		return mux == RCLK_6141_MUX_COPY1 && ctrl == requested ? 0 : -EIO;
	if (mux == RCLK_6141_MUX_COPY1) {
		for (i = 0; i < ARRAY_SIZE(rclk_6141_sources); i++)
			if (ctrl == rclk_6141_sources[i].ctrl)
				return sysfs_emit(buf, "%s\n", rclk_6141_sources[i].name);
	}
	return sysfs_emit(buf, "0x%04x 0x%04x\n", mux, ctrl);
}

static int phy_1781_read_all(u16 *regs)
{
	int i, val;

	for (i = 0; i < RCLK_1781_PORTS; i++) {
		val = phy_mdio(0, i, PHY_C22_PAGE(RCLK_1781_PAGE),
			       RCLK_1781_REG, false, 0);
		if (val < 0)
			return val;
		regs[i] = val;
	}
	return 0;
}

static int phy_1781_show(char *buf)
{
	u16 regs[RCLK_1781_PORTS];
	int active = -1, i, ret;

	ret = phy_1781_read_all(regs);
	if (ret)
		return ret;
	for (i = 0; i < RCLK_1781_PORTS; i++) {
		if (!(regs[i] & RCLK_1781_SEL1))
			continue;
		if (active >= 0)
			return -EIO;
		active = i;
	}
	return active >= 0 ? sysfs_emit(buf, "%d\n", active) : sysfs_emit(buf, "off\n");
}

static int phy_1781_store(int port)
{
	unsigned int mode = PHY_C22_PAGE(RCLK_1781_PAGE);
	u16 regs[RCLK_1781_PORTS], next;
	u16 sel = RCLK_1781_SEL1 | RCLK_1781_SEL2;
	int i, ret;

	ret = phy_1781_read_all(regs);
	if (ret)
		return ret;

	for (i = 0; i < RCLK_1781_PORTS; i++) {
		if (i == port || !(regs[i] & sel))
			continue;
		next = regs[i] & ~sel;
		ret = phy_mdio(0, i, mode, RCLK_1781_REG, true, next);
		if (ret)
			return ret;
		ret = phy_mdio(0, i, mode, RCLK_1781_REG, false, 0);
		if (ret < 0)
			return ret;
		if (ret & sel)
			return -EIO;
	}
	if (port >= 0) {
		next = (regs[port] & ~sel) | RCLK_1781_ENABLE;
		ret = phy_mdio(0, port, mode, RCLK_1781_REG, true, next);
		if (ret)
			return ret;
	}

	ret = phy_1781_read_all(regs);
	if (ret)
		return ret;
	for (i = 0; i < RCLK_1781_PORTS; i++) {
		if (i == port) {
			if ((regs[i] & (RCLK_1781_ENABLE | sel)) != RCLK_1781_ENABLE)
				return -EIO;
		} else if (regs[i] & sel) {
			return -EIO;
		}
	}
	return 0;
}

static int phy_2540_show(char *buf)
{
	unsigned int mode = PHY_C45_DEV(31);
	int lmac, val;

	for (lmac = 0; lmac < RCLK_2540_PORTS; lmac++) {
		val = phy_mdio(1, lmac, mode, RCLK_2540_REG, false, 0);
		if (val < 0)
			return val;
		if (val & RCLK_2540_ENABLE)
			return sysfs_emit(buf, "%d\n", lmac);
	}
	return sysfs_emit(buf, "off\n");
}

static int phy_2540_store(int port)
{
	unsigned int mode = PHY_C45_DEV(31);
	int lmac, val, ret;
	u16 next;

	for (lmac = 0; lmac < RCLK_2540_PORTS; lmac++) {
		if (lmac == port)
			continue;
		val = phy_mdio(1, lmac, mode, RCLK_2540_REG, false, 0);
		if (val < 0)
			return val;
		if (val & RCLK_2540_ENABLE) {
			ret = phy_mdio(1, lmac, mode, RCLK_2540_REG, true,
				       val & ~RCLK_2540_ENABLE);
			if (ret)
				return ret;
		}
	}
	if (port < 0)
		return 0;

	val = phy_mdio(1, port, mode, RCLK_2540_REG, false, 0);
	if (val < 0)
		return val;
	next = val | RCLK_2540_ENABLE;
	ret = phy_mdio(1, port, mode, RCLK_2540_REG, true, next);
	if (ret)
		return ret;
	val = phy_mdio(1, port, mode, RCLK_2540_REG, false, 0);
	if (val < 0)
		return val;
	return (val & RCLK_2540_ENABLE) ? 0 : -EIO;
}

static int parse_port(const char *buf, int max_ports, int *port)
{
	int val;

	if (sysfs_streq(buf, "off")) {
		*port = -1;
		return 0;
	}
	if (kstrtoint(buf, 10, &val) || val < 0 || val >= max_ports)
		return -EINVAL;
	*port = val;
	return 0;
}

static struct kobj_attribute rclk0, rclk2;

static ssize_t rclk_show(struct kobject *kobj, struct kobj_attribute *attr,
			 char *buf)
{
	u64 value;
	int ret;

	mutex_lock(&rclk_lock);
	if (attr == &rclk2) {
		value = readq(gpio_clk);
		if (phy_mode == RCLK_MODE_88X6141 &&
		    (value == GPIO_CLK_X1 || value == GPIO_CLK_X2))
			ret = sysfs_emit(buf, "%s\n", value == GPIO_CLK_X1 ? "x1" : "x2");
		else if (value == 0)
			ret = sysfs_emit(buf, "off\n");
		else
			ret = sysfs_emit(buf, "0x%llx\n", value);
	} else if (phy_mode == RCLK_MODE_88E1781_2540) {
		ret = attr == &rclk0 ? phy_1781_show(buf) : phy_2540_show(buf);
	} else {
		ret = phy_6141_rclk(attr == &rclk0 ? 2 : 0, 0, buf);
	}
	mutex_unlock(&rclk_lock);
	return ret;
}

static ssize_t rclk_store(struct kobject *kobj, struct kobj_attribute *attr,
			  const char *buf, size_t count)
{
	u64 value;
	int port, ret = -EINVAL;

	mutex_lock(&rclk_lock);
	if (attr == &rclk2) {
		if (sysfs_streq(buf, "off"))
			value = 0;
		else if (phy_mode == RCLK_MODE_88X6141 && sysfs_streq(buf, "x1"))
			value = GPIO_CLK_X1;
		else if (phy_mode == RCLK_MODE_88X6141 && sysfs_streq(buf, "x2"))
			value = GPIO_CLK_X2;
		else if (kstrtou64(buf, 0, &value))
			goto out;
		writeq(value, gpio_clk);
		ret = readq(gpio_clk) == value ? 0 : -EIO;
	} else if (phy_mode == RCLK_MODE_88E1781_2540) {
		if (attr == &rclk0) {
			ret = parse_port(buf, RCLK_1781_PORTS, &port);
			if (!ret)
				ret = phy_1781_store(port);
		} else {
			ret = parse_port(buf, RCLK_2540_PORTS, &port);
			if (!ret)
				ret = phy_2540_store(port);
		}
	} else {
		unsigned int i;

		for (i = 0; i < ARRAY_SIZE(rclk_6141_sources); i++) {
			if (!sysfs_streq(buf, rclk_6141_sources[i].name) &&
			    !(i == 0 && sysfs_streq(buf, "1")))
				continue;
			ret = phy_6141_rclk(attr == &rclk0 ? 2 : 0,
					    rclk_6141_sources[i].ctrl, NULL);
			break;
		}
	}
out:
	mutex_unlock(&rclk_lock);
	return ret ? ret : count;
}

static struct kobj_attribute rclk0 = __ATTR(rclk0, 0644, rclk_show, rclk_store);
static struct kobj_attribute rclk1 = __ATTR(rclk1, 0644, rclk_show, rclk_store);
static struct kobj_attribute rclk2 = __ATTR(rclk2, 0644, rclk_show, rclk_store);

static struct attribute *rclk_attrs[] = {
	&rclk0.attr, &rclk1.attr, &rclk2.attr, NULL,
};

static const struct attribute_group rclk_group = { .attrs = rclk_attrs };

static int __init synce_rclk_init(void)
{
	int id0, id1, ret = -ENOMEM;

	gpio_clk = ioremap(GPIO_CLK_SYNCE0, sizeof(u64));
	if (!gpio_clk)
		return ret;

	id0 = phy_mdio(0, 0, PHY_C22_PAGE(0), 2, false, 0);
	id1 = phy_mdio(1, 0, PHY_C45_DEV(1), 2, false, 0);
	if (id0 == PHY_OUI_MARVELL && id1 == PHY_OUI_MARVELL)
		phy_mode = RCLK_MODE_88E1781_2540;
	else
		phy_mode = RCLK_MODE_88X6141;

	synce_kobj = kobject_create_and_add("synce", kernel_kobj);
	if (synce_kobj) {
		ret = sysfs_create_group(synce_kobj, &rclk_group);
		if (!ret)
			return 0;
		kobject_put(synce_kobj);
	}
	iounmap(gpio_clk);
	return ret;
}

static void __exit synce_rclk_exit(void)
{
	sysfs_remove_group(synce_kobj, &rclk_group);
	kobject_put(synce_kobj);
	iounmap(gpio_clk);
}

module_init(synce_rclk_init);
module_exit(synce_rclk_exit);
MODULE_DESCRIPTION("CN10K SyncE recovered clock selectors");
MODULE_LICENSE("GPL");

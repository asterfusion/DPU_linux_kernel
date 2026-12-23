/* SPDX-License-Identifier: GPL-2.0 */
#ifndef CGX_SFP_PHY_H
#define CGX_SFP_PHY_H

#include <linux/types.h>

struct cgx;
struct lmac;
struct rvu;
struct cgx_link_event;
struct cgx_link_user_info;

enum cgx_sfp_phy_type {
	CGX_SFP_PHY_UNKNOWN,
	CGX_SFP_PHY_NONE,
	CGX_SFP_PHY_AQR,
};

struct lmac *cgx_sfp_lock_port(struct cgx *cgx, u8 cgx_id, u8 lmac_id);
void cgx_sfp_phy_init(struct lmac *lmac);
void cgx_sfp_phy_exit(struct lmac *lmac);
void cgx_sfp_link_down(struct cgx_link_user_info *info);
bool cgx_sfp_resolve_link_event(struct rvu *rvu, struct cgx_link_event *event,
				bool *clear_xoff);

#endif

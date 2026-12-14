// SPDX-License-Identifier: GPL-2.0
/* Copyright(c) 2020 - 2023 Allwinner Technology Co.,Ltd. All rights reserved.
 * Allwinner USB3.0/PCIE/DisplayPort Combo Phy driver
 * Copyright (C) 2024 Allwinner Electronics Co., Ltd.
 * Internal 100 MHz register sequence adapted from sunxi-cadence-combophy.c.
 */
#include "a733_pcie.h"
#include "a733_pcie_phy.h"
int a733_pcie_phy_address(uintptr_t a,unsigned width,unsigned writing)
{
    if(!writing && a==A733_PCIE_PHY_LOCK && width==4)return 1;
    for(unsigned i=0;i<a733_pcie_phy_sequence_count;++i)
        if(a733_pcie_phy_sequence[i].address==a&&a733_pcie_phy_sequence[i].width==width)return 1;
    for(unsigned i=0;i<a733_pcie_phy_finish_count;++i)
        if(a733_pcie_phy_finish[i].address==a&&a733_pcie_phy_finish[i].width==width)return 1;
    return 0;
}
/* Each table run is written in one call; only the PLL lock wait between the
 * sequence and the finish entries returns to the caller. Every access keeps
 * its own deadline check. */
int a733_pcie_phy_step(struct a733_pcie *p)
{
    const unsigned count=a733_pcie_phy_sequence_count;
    const struct a733_pcie_phy_step *s;
    for(;;) {
        uint32_t old=0;
        if(p->phy_index==count) {
            if(p->last_now<p->wait_until)return 0;
            if(!a733_pcie_read(p,A733_PCIE_PHY_LOCK,4,&old))return -1;
            if(!(old&1)) {p->wait_until=p->last_now+100;return 0;}
            ++p->phy_index;continue;
        }
        if(p->phy_index<count)s=&a733_pcie_phy_sequence[p->phy_index];
        else if(p->phy_index-count-1<a733_pcie_phy_finish_count)s=&a733_pcie_phy_finish[p->phy_index-count-1];
        else return 1;
        uint32_t full=s->width==2?0xffffu:UINT32_MAX;
        if(s->mask!=full&&!a733_pcie_read(p,s->address,s->width,&old))return -1;
        if(!a733_pcie_write(p,s->address,s->width,(old&~s->mask)|s->value))return -1;
        ++p->phy_index;
        if(p->phy_index==count){p->wait_until=p->last_now+100;return 0;}
    }
}

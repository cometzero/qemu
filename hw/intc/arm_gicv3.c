/*
 * ARM Generic Interrupt Controller v3 (emulation)
 *
 * Copyright (c) 2015 Huawei.
 * Copyright (c) 2016 Linaro Limited
 * Written by Shlomo Pongratz, Peter Maydell
 *
 * This code is licensed under the GPL, version 2 or (at your option)
 * any later version.
 */

/* This file contains implementation code for an interrupt controller
 * which implements the GICv3 architecture. Specifically this is where
 * the device class itself and the functions for handling interrupts
 * coming in and going out live.
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/module.h"
#include "hw/intc/arm_gicv3.h"
#include "gicv3_internal.h"

static bool irqbetter(GICv3CPUState *cs, int irq, uint8_t prio, bool nmi)
{
    /* Return true if this IRQ at this priority should take
     * precedence over the current recorded highest priority
     * pending interrupt for this CPU. We also return true if
     * the current recorded highest priority pending interrupt
     * is the same as this one (a property which the calling code
     * relies on).
     */
    if (prio != cs->hppi.prio) {
        return prio < cs->hppi.prio;
    }

    /*
     * The same priority IRQ with non-maskable property should signal to
     * the CPU as it have the priority higher than the labelled 0x80 or 0x00.
     */
    if (nmi != cs->hppi.nmi) {
        return nmi;
    }

    /* If multiple pending interrupts have the same priority then it is an
     * IMPDEF choice which of them to signal to the CPU. We choose to
     * signal the one with the lowest interrupt number.
     */
    if (irq <= cs->hppi.irq) {
        return true;
    }
    return false;
}

static uint32_t gicv3_filter_spi_views(GICv3State *s, const uint32_t *views,
                                       int first, uint32_t pending,
                                       uint32_t group, uint32_t grpmod)
{
    if (s->multi_view) {
        for (uint32_t bits = pending; bits; bits &= bits - 1) {
            unsigned bit = ctz32(bits);
            unsigned id = first + bit;
            unsigned view = extract32(views[id / 16], (id % 16) * 2, 2);
            unsigned enable = (group & BIT(bit)) ? GICD_CTLR_EN_GRP1NS :
                (grpmod & BIT(bit)) ? GICD_CTLR_EN_GRP1S : GICD_CTLR_EN_GRP0;

            if (!(s->gicd_view_ctlr[view] & enable)) {
                pending &= ~BIT(bit);
            }
        }
    }
    return pending;
}

static uint32_t gicd_int_pending(GICv3State *s, int irq)
{
    /* Recalculate which distributor interrupts are actually pending
     * in the group of 32 interrupts starting at irq (which should be a multiple
     * of 32), and return a 32-bit integer which has a bit set for each
     * interrupt that is eligible to be signaled to the CPU interface.
     *
     * An interrupt is pending if:
     *  + the PENDING latch is set OR it is level triggered and the input is 1
     *  + its ENABLE bit is set
     *  + the GICD enable bit for its group is set
     *  + its ACTIVE bit is not set (otherwise it would be Active+Pending)
     * Conveniently we can bulk-calculate this with bitwise operations.
     */
    uint32_t pend, grpmask;
    uint32_t pending = *gic_bmp_ptr32(s->pending, irq);
    uint32_t edge_trigger = *gic_bmp_ptr32(s->edge_trigger, irq);
    uint32_t level = *gic_bmp_ptr32(s->level, irq);
    uint32_t group = *gic_bmp_ptr32(s->group, irq);
    uint32_t grpmod = *gic_bmp_ptr32(s->grpmod, irq);
    uint32_t enable = *gic_bmp_ptr32(s->enabled, irq);
    uint32_t active = *gic_bmp_ptr32(s->active, irq);

    pend = pending | (~edge_trigger & level);
    pend &= enable;
    pend &= ~active;

    if (s->gicd_ctlr & GICD_CTLR_DS) {
        grpmod = 0;
    }

    grpmask = 0;
    if (s->gicd_ctlr & GICD_CTLR_EN_GRP1NS) {
        grpmask |= group;
    }
    if (s->gicd_ctlr & GICD_CTLR_EN_GRP1S) {
        grpmask |= (~group & grpmod);
    }
    if (s->gicd_ctlr & GICD_CTLR_EN_GRP0) {
        grpmask |= (~group & ~grpmod);
    }
    pend &= grpmask;

    return gicv3_filter_spi_views(s, s->gicd_iviewr, irq, pend, group, grpmod);
}

static uint32_t gicr_int_pending(GICv3CPUState *cs)
{
    /* Recalculate which redistributor interrupts are actually pending,
     * and return a 32-bit integer which has a bit set for each interrupt
     * that is eligible to be signaled to the CPU interface.
     *
     * An interrupt is pending if:
     *  + the PENDING latch is set OR it is level triggered and the input is 1
     *  + its ENABLE bit is set
     *  + the GICD enable bit for its group is set
     *  + its ACTIVE bit is not set (otherwise it would be Active+Pending)
     * Conveniently we can bulk-calculate this with bitwise operations.
     */
    uint32_t pend, grpmask, grpmod;
    uint32_t ctlr = cs->gic->gicd_ctlr;
    if (cs->gic->multi_view)
        ctlr &= ~7u | cs->gic->gicd_view_ctlr[cs->gicr_viewr];

    pend = cs->gicr_ipendr0 | (~cs->edge_trigger & cs->level);
    pend &= cs->gicr_ienabler0;
    pend &= ~cs->gicr_iactiver0;

    if (cs->gic->gicd_ctlr & GICD_CTLR_DS) {
        grpmod = 0;
    } else {
        grpmod = cs->gicr_igrpmodr0;
    }

    grpmask = 0;
    if (ctlr & GICD_CTLR_EN_GRP1NS) {
        grpmask |= cs->gicr_igroupr0;
    }
    if (ctlr & GICD_CTLR_EN_GRP1S) {
        grpmask |= (~cs->gicr_igroupr0 & grpmod);
    }
    if (ctlr & GICD_CTLR_EN_GRP0) {
        grpmask |= (~cs->gicr_igroupr0 & ~grpmod);
    }
    pend &= grpmask;

    return pend;
}

static uint32_t gicv3_espi_int_pending(GICv3State *s, int index)
{
    uint32_t pending = *gic_bmp_ptr32(s->espi_pending, index);
    uint32_t edge = *gic_bmp_ptr32(s->espi_edge_trigger, index);
    uint32_t level = *gic_bmp_ptr32(s->espi_level, index);
    uint32_t group = *gic_bmp_ptr32(s->espi_group, index);
    uint32_t grpmod = *gic_bmp_ptr32(s->espi_grpmod, index);
    uint32_t enabled = *gic_bmp_ptr32(s->espi_enabled, index);
    uint32_t active = *gic_bmp_ptr32(s->espi_active, index);
    uint32_t grpmask = 0;

    pending = (pending | (~edge & level)) & enabled & ~active;
    if (s->gicd_ctlr & GICD_CTLR_DS) {
        grpmod = 0;
    }
    if (s->gicd_ctlr & GICD_CTLR_EN_GRP1NS) {
        grpmask |= group;
    }
    if (s->gicd_ctlr & GICD_CTLR_EN_GRP1S) {
        grpmask |= ~group & grpmod;
    }
    if (s->gicd_ctlr & GICD_CTLR_EN_GRP0) {
        grpmask |= ~group & ~grpmod;
    }
    return gicv3_filter_spi_views(s, s->gicd_iviewre, index, pending & grpmask,
                                  group, grpmod);
}

static uint32_t gicr_eppi_int_pending(GICv3CPUState *cs, int index)
{
    uint32_t pending = *gic_bmp_ptr32(cs->eppi_pending, index);
    uint32_t edge = *gic_bmp_ptr32(cs->eppi_edge_trigger, index);
    uint32_t level = *gic_bmp_ptr32(cs->eppi_level, index);
    uint32_t group = *gic_bmp_ptr32(cs->eppi_group, index);
    uint32_t grpmod = *gic_bmp_ptr32(cs->eppi_grpmod, index);
    uint32_t enabled = *gic_bmp_ptr32(cs->eppi_enabled, index);
    uint32_t active = *gic_bmp_ptr32(cs->eppi_active, index);
    uint32_t grpmask = 0;
    uint32_t ctlr = cs->gic->gicd_ctlr;

    if (cs->gic->multi_view) {
        ctlr &= ~7u | cs->gic->gicd_view_ctlr[cs->gicr_viewr];
    }

    pending = (pending | (~edge & level)) & enabled & ~active;
    if (ctlr & GICD_CTLR_DS) {
        grpmod = 0;
    }
    if (ctlr & GICD_CTLR_EN_GRP1NS) {
        grpmask |= group;
    }
    if (ctlr & GICD_CTLR_EN_GRP1S) {
        grpmask |= ~group & grpmod;
    }
    if (ctlr & GICD_CTLR_EN_GRP0) {
        grpmask |= ~group & ~grpmod;
    }
    return pending & grpmask;
}

static bool gicv3_get_priority(GICv3CPUState *cs, int irq, uint8_t *prio)
{
    GICv3State *s = cs->gic;
    uint32_t nmi = 0x0;
    int index;

    if (irq < GIC_INTERNAL) {
        nmi = extract32(cs->gicr_inmir0, irq, 1);
    } else if (irq >= GICV3_EPPI_INTID_START &&
               irq - GICV3_EPPI_INTID_START < s->num_eppi) {
        index = irq - GICV3_EPPI_INTID_START;
        nmi = test_bit32(index, cs->eppi_nmi);
    } else if (irq >= GICV3_ESPI_INTID_START &&
               irq - GICV3_ESPI_INTID_START < s->num_espi) {
        index = irq - GICV3_ESPI_INTID_START;
        nmi = test_bit32(index, s->espi_nmi);
    } else {
        g_assert(irq < s->num_irq);
        nmi = *gic_bmp_ptr32(s->nmi, irq);
        nmi = nmi & (1 << (irq & 0x1f));
    }

    if (nmi) {
        if (!(s->gicd_ctlr & GICD_CTLR_DS) &&
            gicv3_irq_group(s, cs, irq) == GICV3_G1NS) {
            *prio = 0x80;
        } else {
            *prio = 0x0;
        }

        return true;
    }

    if (irq < GIC_INTERNAL) {
        *prio = cs->gicr_ipriorityr[irq];
    } else if (irq >= GICV3_EPPI_INTID_START &&
               irq - GICV3_EPPI_INTID_START < s->num_eppi) {
        *prio = cs->eppi_priority[irq - GICV3_EPPI_INTID_START];
    } else if (irq >= GICV3_ESPI_INTID_START &&
               irq - GICV3_ESPI_INTID_START < s->num_espi) {
        *prio = s->espi_priority[irq - GICV3_ESPI_INTID_START];
    } else {
        *prio = s->gicd_ipriority[irq];
    }

    return false;
}

/* Update the interrupt status after state in a redistributor
 * or CPU interface has changed, but don't tell the CPU i/f.
 */
static void gicv3_redist_update_noirqset(GICv3CPUState *cs)
{
    /* Find the highest priority pending interrupt among the
     * redistributor interrupts (SGIs and PPIs).
     */
    bool seenbetter = false;
    uint8_t prio;
    int i;
    uint32_t pend;
    uint32_t eppi_pending = 0;
    bool nmi = false;

    /* Find out which redistributor interrupts are eligible to be
     * signaled to the CPU interface.
     */
    pend = gicr_int_pending(cs);

    if (pend) {
        for (i = 0; i < GIC_INTERNAL; i++) {
            if (!(pend & (1 << i))) {
                continue;
            }
            nmi = gicv3_get_priority(cs, i, &prio);
            if (irqbetter(cs, i, prio, nmi)) {
                cs->hppi.irq = i;
                cs->hppi.prio = prio;
                cs->hppi.nmi = nmi;
                seenbetter = true;
            }
        }
    }

    for (i = 0; i < cs->gic->num_eppi; i++) {
        int intid = GICV3_EPPI_INTID_START + i;

        if ((i & 0x1f) == 0) {
            eppi_pending = gicr_eppi_int_pending(cs, i);
        }
        if (!(eppi_pending & BIT(i & 0x1f))) {
            continue;
        }
        nmi = gicv3_get_priority(cs, intid, &prio);
        if (irqbetter(cs, intid, prio, nmi)) {
            cs->hppi.irq = intid;
            cs->hppi.prio = prio;
            cs->hppi.nmi = nmi;
            seenbetter = true;
        }
    }

    if (seenbetter) {
        cs->hppi.grp = gicv3_irq_group(cs->gic, cs, cs->hppi.irq);
    }

    if ((cs->gicr_ctlr & GICR_CTLR_ENABLE_LPIS) && cs->gic->lpi_enable &&
        (cs->gic->gicd_ctlr & GICD_CTLR_EN_GRP1NS) &&
        (cs->hpplpi.prio != 0xff)) {
        if (irqbetter(cs, cs->hpplpi.irq, cs->hpplpi.prio, cs->hpplpi.nmi)) {
            cs->hppi.irq = cs->hpplpi.irq;
            cs->hppi.prio = cs->hpplpi.prio;
            cs->hppi.nmi = cs->hpplpi.nmi;
            cs->hppi.grp = cs->hpplpi.grp;
            seenbetter = true;
        }
    }

    /* If the best interrupt we just found would preempt whatever
     * was the previous best interrupt before this update, then
     * we know it's definitely the best one now.
     * If we didn't find an interrupt that would preempt the previous
     * best, and the previous best is outside our range (or there was no
     * previous pending interrupt at all), then that is still valid, and
     * we leave it as the best.
     * Otherwise, we need to do a full update (because the previous best
     * interrupt has reduced in priority and any other interrupt could
     * now be the new best one).
     */
    if (!seenbetter && cs->hppi.prio != 0xff &&
        (cs->hppi.irq < GIC_INTERNAL ||
         (cs->hppi.irq >= GICV3_EPPI_INTID_START &&
          cs->hppi.irq - GICV3_EPPI_INTID_START < cs->gic->num_eppi) ||
         cs->hppi.irq >= GICV3_LPI_INTID_START)) {
        gicv3_full_update_noirqset(cs->gic);
    }
}

/* Update the GIC status after state in a redistributor or
 * CPU interface has changed, and inform the CPU i/f of
 * its new highest priority pending interrupt.
 */
void gicv3_redist_update(GICv3CPUState *cs)
{
    gicv3_redist_update_noirqset(cs);
    gicv3_cpuif_update(cs);
}

/* Update the GIC status after state in the distributor has
 * changed affecting @len interrupts starting at @start,
 * but don't tell the CPU i/f.
 */
static void gicv3_update_noirqset(GICv3State *s, int start, int len)
{
    int i;
    uint8_t prio;
    uint32_t pend = 0;
    bool nmi = false;

    assert(start >= GIC_INTERNAL);
    assert(len > 0);

    for (i = 0; i < s->num_cpu; i++) {
        s->cpu[i].seenbetter = false;
    }

    /* Find the highest priority pending interrupt in this range. */
    for (i = start; i < start + len; i++) {
        GICv3CPUState *cs;

        if (i == start || (i & 0x1f) == 0) {
            /* Calculate the next 32 bits worth of pending status */
            pend = gicd_int_pending(s, i & ~0x1f);
        }

        if (!(pend & (1 << (i & 0x1f)))) {
            continue;
        }
        if (s->gic720ae && extract64(s->gicd_irouter[i], 31, 1)) {
            gicv3_cache_target_cpustate(s, i);
        }
        cs = s->gicd_irouter_target[i];
        if (!cs) {
            /* Interrupts targeting no implemented CPU should remain pending
             * and not be forwarded to any CPU.
             */
            continue;
        }
        nmi = gicv3_get_priority(cs, i, &prio);
        if (irqbetter(cs, i, prio, nmi)) {
            cs->hppi.irq = i;
            cs->hppi.prio = prio;
            cs->hppi.nmi = nmi;
            cs->seenbetter = true;
        }
    }

    /* If the best interrupt we just found would preempt whatever
     * was the previous best interrupt before this update, then
     * we know it's definitely the best one now.
     * If we didn't find an interrupt that would preempt the previous
     * best, and the previous best is outside our range (or there was
     * no previous pending interrupt at all), then that
     * is still valid, and we leave it as the best.
     * Otherwise, we need to do a full update (because the previous best
     * interrupt has reduced in priority and any other interrupt could
     * now be the new best one).
     */
    for (i = 0; i < s->num_cpu; i++) {
        GICv3CPUState *cs = &s->cpu[i];

        if (cs->seenbetter) {
            cs->hppi.grp = gicv3_irq_group(cs->gic, cs, cs->hppi.irq);
        }

        if (!cs->seenbetter && cs->hppi.prio != 0xff &&
            cs->hppi.irq >= start && cs->hppi.irq < start + len) {
            gicv3_full_update_noirqset(s);
            break;
        }
    }
}

static void gicv3_espi_update_noirqset(GICv3State *s)
{
    int i;
    uint32_t pending = 0;

    for (i = 0; i < s->num_espi; i++) {
        GICv3CPUState *cs;
        int intid = GICV3_ESPI_INTID_START + i;
        uint8_t prio;
        bool nmi;

        if ((i & 0x1f) == 0) {
            pending = gicv3_espi_int_pending(s, i);
        }
        if (!(pending & BIT(i & 0x1f))) {
            continue;
        }
        if (s->gic720ae && extract64(s->espi_irouter[i], 31, 1)) {
            gicv3_cache_espi_target_cpustate(s, i);
        }
        cs = s->espi_irouter_target[i];
        if (!cs) {
            continue;
        }
        nmi = gicv3_get_priority(cs, intid, &prio);
        if (irqbetter(cs, intid, prio, nmi)) {
            cs->hppi.irq = intid;
            cs->hppi.prio = prio;
            cs->hppi.nmi = nmi;
            cs->hppi.grp = gicv3_irq_group(s, cs, intid);
        }
    }
}

void gicv3_update(GICv3State *s, int start, int len)
{
    int i;

    gicv3_update_noirqset(s, start, len);
    for (i = 0; i < s->num_cpu; i++) {
        gicv3_cpuif_update(&s->cpu[i]);
    }
}

void gicv3_full_update_noirqset(GICv3State *s)
{
    /* Completely recalculate the GIC status from scratch, but
     * don't update any outbound IRQ lines.
     */
    int i;

    for (i = 0; i < s->num_cpu; i++) {
        s->cpu[i].hppi.prio = 0xff;
        s->cpu[i].hppi.nmi = false;
    }

    /* Note that we can guarantee that these functions will not
     * recursively call back into gicv3_full_update(), because
     * at each point the "previous best" is always outside the
     * range we ask them to update.
     */
    if (s->num_irq > GIC_INTERNAL) {
        gicv3_update_noirqset(s, GIC_INTERNAL,
                              s->num_irq - GIC_INTERNAL);
    }
    gicv3_espi_update_noirqset(s);

    for (i = 0; i < s->num_cpu; i++) {
        gicv3_redist_update_noirqset(&s->cpu[i]);
    }
}

void gicv3_full_update(GICv3State *s)
{
    /* Completely recalculate the GIC status from scratch, including
     * updating outbound IRQ lines.
     */
    int i;

    gicv3_full_update_noirqset(s);
    for (i = 0; i < s->num_cpu; i++) {
        gicv3_cpuif_update(&s->cpu[i]);
    }
}

static void arm_gicv3_post_load(GICv3State *s)
{
    int i;
    /* Recalculate our cached idea of the current highest priority
     * pending interrupt, but don't set IRQ or FIQ lines.
     */
    for (i = 0; i < s->num_cpu; i++) {
        gicv3_redist_update_lpi_only(&s->cpu[i]);
    }
    gicv3_full_update_noirqset(s);
    /* Repopulate the cache of GICv3CPUState pointers for target CPUs */
    gicv3_cache_all_target_cpustates(s);
    gicv3_cache_all_espi_target_cpustates(s);
}

static const MemoryRegionOps gic_ops[] = {
    {
        .read_with_attrs = gicv3_dist_read,
        .write_with_attrs = gicv3_dist_write,
        .endianness = DEVICE_LITTLE_ENDIAN,
        .valid.min_access_size = 1,
        .valid.max_access_size = 8,
        .impl.min_access_size = 1,
        .impl.max_access_size = 8,
    },
    {
        .read_with_attrs = gicv3_redist_read,
        .write_with_attrs = gicv3_redist_write,
        .endianness = DEVICE_LITTLE_ENDIAN,
        .valid.min_access_size = 1,
        .valid.max_access_size = 8,
        .impl.min_access_size = 1,
        .impl.max_access_size = 8,
    }
};

static void arm_gic_realize(DeviceState *dev, Error **errp)
{
    /* Device instance realize function for the GIC sysbus device */
    GICv3State *s = ARM_GICV3(dev);
    ARMGICv3Class *agc = ARM_GICV3_GET_CLASS(s);
    Error *local_err = NULL;

    agc->parent_realize(dev, &local_err);
    if (local_err) {
        error_propagate(errp, local_err);
        return;
    }

    gicv3_init_irqs_and_mmio(s, gicv3_set_irq, gic_ops);

    gicv3_init_cpuif(s, errp);
}

static void arm_gicv3_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ARMGICv3CommonClass *agcc = ARM_GICV3_COMMON_CLASS(klass);
    ARMGICv3Class *agc = ARM_GICV3_CLASS(klass);

    agcc->post_load = arm_gicv3_post_load;
    device_class_set_parent_realize(dc, arm_gic_realize, &agc->parent_realize);
}

static const TypeInfo arm_gicv3_info = {
    .name = TYPE_ARM_GICV3,
    .parent = TYPE_ARM_GICV3_COMMON,
    .instance_size = sizeof(GICv3State),
    .class_init = arm_gicv3_class_init,
    .class_size = sizeof(ARMGICv3Class),
};

static void arm_gicv3_register_types(void)
{
    type_register_static(&arm_gicv3_info);
}

type_init(arm_gicv3_register_types)

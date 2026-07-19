/*
 * QTest for a platform-only SMMUv3 instance
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "libqtest.h"

static void test_platform_only_realize(void)
{
    QTestState *qts;

    if (!qtest_has_machine("virt") || !qtest_has_device("arm-smmuv3")) {
        g_test_skip("virt machine or arm-smmuv3 device not available");
        return;
    }
    if (!qtest_has_device("arm-gicv3")) {
        g_test_skip("gicv3 not available");
        return;
    }

    qts = qtest_init("-machine virt,acpi=off,gic-version=3 "
                     "-device arm-smmuv3,id=platform-smmu");
    g_assert_true(qtest_qom_get_bool(qts,
                                    "/machine/peripheral/platform-smmu",
                                    "realized"));
    qtest_quit(qts);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("/smmuv3/platform-only/realize",
                   test_platform_only_realize);
    return g_test_run();
}

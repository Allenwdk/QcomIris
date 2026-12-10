/* SPDX-License-Identifier: GPL-2.0-only */
#include "QcomIrisCore.h"
#include <assert.h>
#include <stdio.h>

struct power_fixture {
    unsigned unloads;
    unsigned irq_masks;
    unsigned hardware_offs;
    unsigned controller_offs;
    int unload_error;
    int controller_error;
};

static int unload(void *context)
{
    struct power_fixture *fixture = context;
    ++fixture->unloads;
    return fixture->unload_error;
}

static void mask_irq(void *context)
{
    struct power_fixture *fixture = context;
    ++fixture->irq_masks;
}

static uint32_t read_collapsed_vpu(void *context, uint32_t offset)
{
    struct power_fixture *fixture = context;
    (void)offset;
    assert(fixture->irq_masks != 0);
    return 0;
}

static int hardware_off(void *context)
{
    struct power_fixture *fixture = context;
    assert(fixture->irq_masks != 0);
    ++fixture->hardware_offs;
    return 0;
}

static int controller_off(void *context)
{
    struct power_fixture *fixture = context;
    assert(fixture->hardware_offs > fixture->controller_offs);
    ++fixture->controller_offs;
    return fixture->controller_error;
}

int main(void)
{
    struct power_fixture fixture = {.unload_error = -5, .controller_error = -5};
    const struct qcom_iris_core_ops ops = {
        .context = &fixture,
        .unload_firmware = unload,
        .disable_irq = mask_irq,
        .power_off_hardware = hardware_off,
        .power_off_controller = controller_off,
    };
    const struct qcom_iris_vpu_io io = {
        .context = &fixture,
        .read = read_collapsed_vpu,
    };
    const struct qcom_iris_queues queues = {0};
    struct qcom_iris_core core;

    qcom_iris_core_setup(&core, &ops, &io, &queues, NULL, 0, 1);
    core.state = QcomIrisCoreInit;
    core.firmware_loaded = true;
    core.powered = true;

    assert(qcom_iris_core_deinit(&core) == -5);
    assert(core.firmware_loaded && core.powered && fixture.hardware_offs == 0);
    assert(core.state == QcomIrisCoreError && core.usage == 0);

    fixture.unload_error = 0;
    assert(qcom_iris_core_deinit(&core) == -5);
    assert(!core.firmware_loaded && core.powered);
    assert(fixture.unloads == 2 && fixture.controller_offs == 1);

    fixture.controller_error = 0;
    assert(qcom_iris_core_deinit(&core) == 0);
    assert(fixture.unloads == 2 && fixture.controller_offs == 2);
    assert(core.state == QcomIrisCoreDeinit && !core.powered && core.usage == 0);
    assert(qcom_iris_core_deinit(&core) == 0 && fixture.controller_offs == 2);

    puts("IRIS_POWER_HOST_TEST=PASS");
    return 0;
}

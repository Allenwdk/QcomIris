/* SPDX-License-Identifier: GPL-2.0-only */
#include "QcomIrisCore.h"
#include <assert.h>
#include <stdio.h>

struct power_fixture {
    unsigned unloads;
    unsigned irq_masks;
    unsigned irq_unmasks;
    unsigned controller_ons;
    unsigned hardware_ons;
    unsigned hardware_offs;
    unsigned controller_offs;
    int unload_error;
    int controller_error;
    int power_on_error;
    bool hw_powered;
};

static int unload(void *context)
{
    struct power_fixture *fixture = context;
    /* PAS_SHUTDOWN must NEVER run while VPU is power-collapsed! */
    assert(fixture->hw_powered);
    ++fixture->unloads;
    return fixture->unload_error;
}

static void enable_irq(void *context)
{
    struct power_fixture *fixture = context;
    ++fixture->irq_unmasks;
}

static void mask_irq(void *context)
{
    struct power_fixture *fixture = context;
    ++fixture->irq_masks;
}

static uint32_t read_collapsed_vpu(void *context, uint32_t offset)
{
    struct power_fixture *fixture = context;
    if (offset == 0xA004CU) return 1U;
    if (offset == 0xE0004U || offset == 0xB0060U) return 1U;
    assert(fixture->irq_masks != 0 || fixture->hw_powered);
    return 0;
}

static void write_vpu(void *context, uint32_t offset, uint32_t value)
{
    (void)context; (void)offset; (void)value;
}

static void delay_us(void *context, unsigned us)
{
    (void)context; (void)us;
}

static int controller_on(void *context)
{
    struct power_fixture *fixture = context;
    ++fixture->controller_ons;
    if (fixture->power_on_error) return fixture->power_on_error;
    fixture->hw_powered = true;
    return 0;
}

static int hardware_on(void *context)
{
    struct power_fixture *fixture = context;
    ++fixture->hardware_ons;
    return 0;
}

static int set_hwmode(void *context)
{
    (void)context;
    return 0;
}

static int set_remote_state(void *context, bool on)
{
    (void)context; (void)on;
    return 0;
}

static uint64_t now_ms(void *context)
{
    (void)context;
    return 1000ULL;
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
    if (!fixture->controller_error) fixture->hw_powered = false;
    return fixture->controller_error;
}

int main(void)
{
    struct power_fixture fixture = {.unload_error = -5, .controller_error = -5, .hw_powered = true};
    const struct qcom_iris_core_ops ops = {
        .context = &fixture,
        .power_on_controller = controller_on,
        .power_on_hardware = hardware_on,
        .set_hwmode = set_hwmode,
        .unload_firmware = unload,
        .enable_irq = enable_irq,
        .disable_irq = mask_irq,
        .power_off_hardware = hardware_off,
        .power_off_controller = controller_off,
        .set_remote_state = set_remote_state,
        .now_ms = now_ms,
    };
    const struct qcom_iris_vpu_io io = {
        .context = &fixture,
        .read = read_collapsed_vpu,
        .write = write_vpu,
        .delay_us = delay_us,
    };
    _Alignas(4096) static uint8_t qmem[QCOM_IRIS_QUEUE_BYTES];
    static uint32_t sfr[16];
    const struct qcom_iris_queues queues = {qmem, 0x26000000U};
    struct qcom_iris_core core;

    qcom_iris_core_setup(&core, &ops, &io, &queues, sfr, 0x26100000U, 1);
    qcom_iris_queues_init(&core.queues, sfr);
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

    /* Regression test for suspended QcomIrisCoreError deinit:
     * must NEVER invoke unload_firmware (PAS_SHUTDOWN) while powered == false. */
    core.state = QcomIrisCoreInit;
    core.firmware_loaded = true;
    core.powered = false;
    core.suspended = true;
    fixture.hw_powered = false;
    fixture.power_on_error = -5;
    assert(qcom_iris_core_deinit(&core) != 0);
    assert(core.state == QcomIrisCoreError && core.suspended && !core.powered && core.firmware_loaded);
    assert(fixture.unloads == 2);
    /* Retry while still unable to resume: must still refuse PAS_SHUTDOWN! */
    assert(qcom_iris_core_deinit(&core) != 0);
    assert(core.state == QcomIrisCoreError && core.suspended && !core.powered && core.firmware_loaded);
    assert(fixture.unloads == 2);
    /* qcom_iris_core_get must also refuse suspended QcomIrisCoreError without clearing suspended. */
    assert(qcom_iris_core_get(&core) < 0);
    assert(core.suspended && !core.powered);
    /* Once resume succeeds, deinit powers on, unloads firmware cleanly, and powers off. */
    fixture.power_on_error = 0;
    assert(qcom_iris_core_deinit(&core) == 0);
    assert(fixture.unloads == 3 && !core.firmware_loaded && !core.powered && !core.suspended);
    assert(core.state == QcomIrisCoreDeinit);

    puts("IRIS_POWER_HOST_TEST=PASS");
    return 0;
}
